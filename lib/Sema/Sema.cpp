// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Sema/Sema.h"

#include "pllvm/IR/Builder.h"
#include "pllvm/Meta/JIT.h"
#include "pllvm/Meta/MetaPackage.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Support/Config.h"
#include "pllvm/Support/Mangling.h"
#include "pllvm/Support/Version.h"

#include "clang-c/Index.h"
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
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>

namespace pllvm {

namespace {

enum InstFlag : uint16_t {
  FlagNUW = 1 << 0,
  FlagNSW = 1 << 1,
  FlagExact = 1 << 2,
  FlagInBounds = 1 << 3,
  FlagVolatile = 1 << 4,
  FlagAtomic = 1 << 5,
  FlagInAlloca = 1 << 6,
  FlagNoUnsignedWrap = FlagNUW,
  FlagNoSignedWrap = FlagNSW,
  FlagExplicitFastMath = 1 << 7,
  FlagNUSW = 1 << 9,
  FlagNNeg = 1 << 10,
  FlagDisjoint = 1 << 11,
  FlagSameSign = 1 << 12,
};

void addRequiredFeature(llvm::SmallVectorImpl<llvm::StringRef> &features,
                        llvm::StringRef feature) {
  for (llvm::StringRef existing : features)
    if (existing == feature)
      return;
  features.push_back(feature);
}

llvm::SmallVector<llvm::StringRef, 2>
explicitIntrinsicFeatures(llvm::StringRef name, llvm::StringRef arch) {
  llvm::SmallVector<llvm::StringRef, 2> features;
  if (arch == "x86") {
    if (name.starts_with("llvm.x86.rdrand."))
      addRequiredFeature(features, "rdrnd");
    else if (name.starts_with("llvm.x86.pclmul"))
      addRequiredFeature(features, "pclmul");
    else if (name.starts_with("llvm.x86.sha"))
      addRequiredFeature(features, "sha");
    else if (name.starts_with("llvm.x86.monitorx"))
      addRequiredFeature(features, "mwaitx");
  } else if (arch == "aarch64") {
    if (name.starts_with("llvm.aarch64.crc32"))
      addRequiredFeature(features, "crc");
    else if (name.starts_with("llvm.aarch64.crypto.sha1") ||
             name.starts_with("llvm.aarch64.crypto.sha256"))
      addRequiredFeature(features, "sha2");
    else if (name.starts_with("llvm.aarch64.crypto.sha512"))
      addRequiredFeature(features, "sha3");
    else if (name.starts_with("llvm.aarch64.crypto.pmull"))
      addRequiredFeature(features, "aes");
    else if (name.starts_with("llvm.aarch64.crypto.sm3"))
      addRequiredFeature(features, "sm4");
  } else if (arch == "arm") {
    if (name.starts_with("llvm.arm.crc32"))
      addRequiredFeature(features, "crc");
    else if (name.starts_with("llvm.arm.cmse."))
      addRequiredFeature(features, "8msecext");
    else if (name.starts_with("llvm.arm.vcvt"))
      addRequiredFeature(features, "vfp3");
    else if (name.starts_with("llvm.arm.qadd") ||
             name.starts_with("llvm.arm.qsub") ||
             name.starts_with("llvm.arm.qasx") ||
             name.starts_with("llvm.arm.qsax") ||
             name.starts_with("llvm.arm.sadd") ||
             name.starts_with("llvm.arm.sasx") ||
             name.starts_with("llvm.arm.ssax") ||
             name.starts_with("llvm.arm.shadd") ||
             name.starts_with("llvm.arm.shasx") ||
             name.starts_with("llvm.arm.shsax") ||
             name.starts_with("llvm.arm.shsub") ||
             name.starts_with("llvm.arm.ssub") ||
             name.starts_with("llvm.arm.ssat") ||
             name.starts_with("llvm.arm.smla") ||
             name.starts_with("llvm.arm.smls") ||
             name.starts_with("llvm.arm.smul") ||
             name.starts_with("llvm.arm.smu") ||
             name.starts_with("llvm.arm.sxtab16") ||
             name.starts_with("llvm.arm.sxtb16") ||
             name.starts_with("llvm.arm.uadd") ||
             name.starts_with("llvm.arm.uasx") ||
             name.starts_with("llvm.arm.usax") ||
             name.starts_with("llvm.arm.uhadd") ||
             name.starts_with("llvm.arm.uhasx") ||
             name.starts_with("llvm.arm.uhsax") ||
             name.starts_with("llvm.arm.uhsub") ||
             name.starts_with("llvm.arm.uqadd") ||
             name.starts_with("llvm.arm.uqsub") ||
             name.starts_with("llvm.arm.usad8") ||
             name.starts_with("llvm.arm.usada8") ||
             name.starts_with("llvm.arm.usub") ||
             name.starts_with("llvm.arm.uxtab16") ||
             name.starts_with("llvm.arm.uxtb16"))
      addRequiredFeature(features, "dsp");
  } else if (arch == "ppc") {
    if (name.starts_with("llvm.ppc.aes."))
      addRequiredFeature(features, "crypto");
    else if (name.starts_with("llvm.ppc.bcd"))
      addRequiredFeature(features, "isa-v206-instructions");
    else if (name.starts_with("llvm.ppc.darn"))
      addRequiredFeature(features, "isa-v30-instructions");
    else if (name.starts_with("llvm.ppc.galois") ||
             name.starts_with("llvm.ppc.cfuged") ||
             name.starts_with("llvm.ppc.pdepd") ||
             name.starts_with("llvm.ppc.pextd") ||
             name.starts_with("llvm.ppc.setb") ||
             name.starts_with("llvm.ppc.cntlzdm") ||
             name.starts_with("llvm.ppc.cnttzdm"))
      addRequiredFeature(features, "isa-v31-instructions");
    else if (name.starts_with("llvm.ppc.tbegin") ||
             name.starts_with("llvm.ppc.tend") ||
             name.starts_with("llvm.ppc.tabort") ||
             name.starts_with("llvm.ppc.tcheck") ||
             name.starts_with("llvm.ppc.treclaim") ||
             name.starts_with("llvm.ppc.trechkpt") ||
             name.starts_with("llvm.ppc.tresume") ||
             name.starts_with("llvm.ppc.tsuspend") ||
             name.starts_with("llvm.ppc.ttest") ||
             name.starts_with("llvm.ppc.tsr"))
      addRequiredFeature(features, "htm");
    else if (name.starts_with("llvm.ppc.xs") || name.starts_with("llvm.ppc.xx"))
      addRequiredFeature(features, "vsx");
    else if (name.starts_with("llvm.ppc.dm"))
      addRequiredFeature(features, "isa-future-instructions");
  } else if (arch == "loongarch") {
    if (name.starts_with("llvm.loongarch.lam"))
      addRequiredFeature(features, "lam-bh");
    else if (name.starts_with("llvm.loongarch.ld.seq.sa") ||
             name.starts_with("llvm.loongarch.st.seq.sa"))
      addRequiredFeature(features, "ld-seq-sa");
  } else if (arch == "hexagon") {
    if (name.starts_with("llvm.hexagon.V"))
      addRequiredFeature(features, "hvx");
  } else if (arch == "ve") {
    if (name.starts_with("llvm.ve."))
      addRequiredFeature(features, "vpu");
  } else if (arch == "nvvm") {
    if (name.starts_with("llvm.nvvm.tcgen05."))
      addRequiredFeature(features, "sm_100a");
    else if (name.starts_with("llvm.nvvm.wgmma."))
      addRequiredFeature(features, "sm_90a");
    else if (name.starts_with("llvm.nvvm.mma."))
      addRequiredFeature(features, "sm_80");
    else if (name.starts_with("llvm.nvvm.ldmatrix."))
      addRequiredFeature(features, "sm_75");
    else if (name.starts_with("llvm.nvvm.cp.async.bulk."))
      addRequiredFeature(features, "sm_90");
    else if (name.starts_with("llvm.nvvm.cp.async."))
      addRequiredFeature(features, "sm_80");
    else if (name.starts_with("llvm.nvvm.elect.sync") ||
             name.starts_with("llvm.nvvm.cluster") ||
             name.starts_with("llvm.nvvm.mapa") ||
             name.starts_with("llvm.nvvm.barrier.cluster") ||
             name.starts_with("llvm.nvvm.tensormap") ||
             name.starts_with("llvm.nvvm.red.async") ||
             name.starts_with("llvm.nvvm.st.async") ||
             name.starts_with("llvm.nvvm.griddepcontrol"))
      addRequiredFeature(features, "sm_90");
    else
      addRequiredFeature(features, "sm_20");
  } else if (arch == "amdgcn") {
    if (name.starts_with("llvm.amdgcn.mfma."))
      addRequiredFeature(features, "gfx9-insts");
    else if (name.starts_with("llvm.amdgcn.wmma."))
      addRequiredFeature(features, "gfx11-insts");
    else if (name.starts_with("llvm.amdgcn.fp8"))
      addRequiredFeature(features, "fp8-insts");
    else if (name.starts_with("llvm.amdgcn.fp4"))
      addRequiredFeature(features, "fp4-cvt-scale-insts");
    else if (name.starts_with("llvm.amdgcn.image."))
      addRequiredFeature(features, "image-insts");
  } else if (arch == "riscv") {
    if (name.starts_with("llvm.riscv.v"))
      addRequiredFeature(features, "v");
    else if (name.starts_with("llvm.riscv.aes"))
      addRequiredFeature(features, "zkne");
    else if (name.starts_with("llvm.riscv.sha"))
      addRequiredFeature(features, "zknh");
    else if (name.starts_with("llvm.riscv.sm3") ||
             name.starts_with("llvm.riscv.sm4"))
      addRequiredFeature(features, "zks");
    else if (name.starts_with("llvm.riscv.clmul"))
      addRequiredFeature(features, "zbc");
    else if (name.starts_with("llvm.riscv.brev8") ||
             name.starts_with("llvm.riscv.bitrev") ||
             name.starts_with("llvm.riscv.shfl") ||
             name.starts_with("llvm.riscv.unshfl") ||
             name.starts_with("llvm.riscv.pack") ||
             name.starts_with("llvm.riscv.zip") ||
             name.starts_with("llvm.riscv.unzip") ||
             name.starts_with("llvm.riscv.orc"))
      addRequiredFeature(features, "zbkb");
    else if (name.starts_with("llvm.riscv.aadd") ||
             name.starts_with("llvm.riscv.aaddu") ||
             name.starts_with("llvm.riscv.asub") ||
             name.starts_with("llvm.riscv.asubu"))
      addRequiredFeature(features, "xandesperf");
  } else if (arch == "wasm") {
    if (name.starts_with("llvm.wasm.relaxed.")) {
      addRequiredFeature(features, "relaxed-simd");
    } else if (name.starts_with("llvm.wasm.memory.atomic")) {
      addRequiredFeature(features, "atomics");
    } else if (name.starts_with("llvm.wasm.table.")) {
      addRequiredFeature(features, "reference-types");
    } else if (name.starts_with("llvm.wasm.catch") ||
               name.starts_with("llvm.wasm.throw") ||
               name.starts_with("llvm.wasm.rethrow") ||
               name.starts_with("llvm.wasm.get.exception") ||
               name.starts_with("llvm.wasm.get.ehselector") ||
               name.starts_with("llvm.wasm.landingpad.index") ||
               name.starts_with("llvm.wasm.lsda")) {
      addRequiredFeature(features, "exception-handling");
    } else if (name.starts_with("llvm.wasm.ref.") ||
               name.starts_with("llvm.wasm.funcref") ||
               name.starts_with("llvm.wasm.externref")) {
      addRequiredFeature(features, "reference-types");
    } else if (name.starts_with("llvm.wasm.memory.copy") ||
               name.starts_with("llvm.wasm.memory.fill") ||
               name.starts_with("llvm.wasm.memory.init") ||
               name.starts_with("llvm.wasm.data.drop") ||
               name.starts_with("llvm.wasm.elem.drop")) {
      addRequiredFeature(features, "bulk-memory");
    } else if (!name.starts_with("llvm.wasm.memory.grow") &&
               !name.starts_with("llvm.wasm.memory.size") &&
               !name.starts_with("llvm.wasm.tls.") &&
               !name.starts_with("llvm.wasm.returnaddress")) {
      addRequiredFeature(features, "simd128");
    }
  }
  return features;
}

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

std::string unquote(llvm::StringRef text) {
  if (text.starts_with("c\""))
    text = text.drop_front(1);
  if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
    std::string result;
    for (size_t i = 1; i + 1 < text.size(); ++i) {
      char c = text[i];
      if (c == '\\' && i + 2 < text.size()) {
        char first = text[i + 1];
        char second = text[i + 2];
        if (first == '\\' || first == '"') {
          result.push_back(first);
          i += 1;
          continue;
        }
        if (llvm::isHexDigit(first) && llvm::isHexDigit(second)) {
          auto hex = [](char h) -> unsigned {
            if (h >= '0' && h <= '9')
              return static_cast<unsigned>(h - '0');
            if (h >= 'a' && h <= 'f')
              return static_cast<unsigned>(h - 'a' + 10);
            return static_cast<unsigned>(h - 'A' + 10);
          };
          result.push_back(static_cast<char>(hex(first) * 16 + hex(second)));
          i += 2;
          continue;
        }
      }
      result.push_back(c);
    }
    return result;
  }
  return text.str();
}

std::string decodeCStringLiteral(llvm::StringRef text) {
  if (text.size() >= 2 && ((text.front() == '"' && text.back() == '"') ||
                           (text.front() == '\'' && text.back() == '\'')))
    text = text.slice(1, text.size() - 1);
  std::string result;
  for (size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (c != '\\' || i + 1 >= text.size()) {
      result.push_back(c);
      continue;
    }
    char escape = text[++i];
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
    case '\\':
    case '"':
    case '\'':
      result.push_back(escape);
      break;
    case 'x': {
      unsigned value = 0;
      size_t digits = 0;
      while (i + 1 < text.size() && digits != 2 &&
             llvm::isHexDigit(text[i + 1])) {
        int digit = llvm::hexDigitValue(text[++i]);
        value = value * 16 + static_cast<unsigned>(digit);
        ++digits;
      }
      result.push_back(static_cast<char>(value));
      break;
    }
    default:
      result.push_back(escape);
      break;
    }
  }
  return result;
}

bool isCIdentifier(llvm::StringRef name) {
  if (name.empty())
    return false;
  auto starts = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
  };
  auto continues = [&](char c) { return starts(c) || (c >= '0' && c <= '9'); };
  if (!starts(name.front()))
    return false;
  return llvm::all_of(name.drop_front(), continues);
}

bool isCKeyword(llvm::StringRef name) {
  static constexpr llvm::StringLiteral keywords[] = {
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
  return llvm::is_contained(keywords, name);
}

bool isReservedCName(llvm::StringRef name) {
  if (name.starts_with("_pllvm_"))
    return true;
  if (name.starts_with("__"))
    return true;
  return name.size() >= 2 && name.front() == '_' && name[1] >= 'A' &&
         name[1] <= 'Z';
}

bool isValidCName(llvm::StringRef name) {
  return isCIdentifier(name) && !isCKeyword(name) && !isReservedCName(name);
}

std::string cNameKind(llvm::StringRef attribute) {
  if (attribute == "c_struct")
    return "a C struct";
  if (attribute == "c_union")
    return "a C union";
  if (attribute == "c_enum")
    return "a C enum";
  return "a C typedef";
}

std::string stripSigil(llvm::StringRef text) {
  if (!text.empty() && (text.front() == '@' || text.front() == '%' ||
                        text.front() == '$' || text.front() == '!'))
    text = text.drop_front();
  return unquote(text);
}

bool isIntegerTypeName(llvm::StringRef name) {
  if (name.size() < 2 || name[0] != 'i')
    return false;
  return llvm::all_of(name.drop_front(),
                      [](char c) { return llvm::isDigit(c); });
}

bool isFloatTypeName(llvm::StringRef name) {
  return name == "half" || name == "bfloat" || name == "float" ||
         name == "double" || name == "x86_fp80" || name == "fp128" ||
         name == "ppc_fp128";
}

bool isTypeStart(const Token &token) {
  switch (token.Kind) {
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

semir::FloatKind getFloatKind(llvm::StringRef name) {
  if (name == "half")
    return semir::FloatKind::Half;
  if (name == "bfloat")
    return semir::FloatKind::BFloat;
  if (name == "float")
    return semir::FloatKind::Float;
  if (name == "x86_fp80")
    return semir::FloatKind::X86_FP80;
  if (name == "fp128")
    return semir::FloatKind::FP128;
  if (name == "ppc_fp128")
    return semir::FloatKind::PPC_FP128;
  return semir::FloatKind::Double;
}

const llvm::fltSemantics &getFloatSemantics(semir::FloatKind kind) {
  switch (kind) {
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

} // namespace

unsigned getPredicate(llvm::StringRef name);

struct Sema::Impl {
  SourceManager &SourceManagerRef;
  ParsedFile &Parsed;
  DiagnosticEngine &Diagnostics;
  SemaOptions Options;
  semir::Module Module;
  Config ConfigData;

  struct FunctionInfo {
    semir::FunctionId ID;
    NodeId Node;
    TokenIndex BodyOpen;
    TokenIndex BodyEnd;
    bool HasBody = false;
    llvm::SmallVector<std::string, 0> ParamNames;
  };

  llvm::SmallVector<FunctionInfo, 0> FunctionInfos;
  llvm::SmallVector<NodeId, 0> TypeDefinitionNodes;
  llvm::SmallVector<NodeId, 0> GlobalNodes;
  llvm::DenseMap<unsigned, llvm::SmallVector<semir::AttributeId, 0>>
      AttributeGroups;
  llvm::StringMap<semir::TypeId> NamedTypes;
  llvm::StringMap<semir::FunctionId> FunctionNames;
  llvm::StringMap<semir::GlobalId> GlobalNames;
  llvm::StringSet<> AliasNames;
  llvm::StringSet<> ImportedSymbols;
  llvm::StringMap<semir::ValueId> NamedValues;
  llvm::StringMap<semir::BlockId> NamedBlocks;
  llvm::StringMap<semir::ComdatId> Comdats;
  llvm::StringMap<semir::TypeId> CRecordTypes;
  llvm::DenseSet<uint32_t> FilledCRecordTypes;
  llvm::StringMap<int64_t> CMacroIntegers;
  std::string CRecordNamespace;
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
  llvm::StringMap<ConstValue> ConstValues;

  struct TemplateParam {
    enum class Kind { Type, Integer, Float, String } ParamKind = Kind::Type;
    std::string Name;
    semir::TypeId Type;
    std::string Constraint;
  };
  struct TemplateDef {
    std::string Name;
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
  };
  llvm::StringMap<TemplateDef> Templates;

  struct ProcValue {
    enum class Kind {
      Invalid,
      Module,
      Function,
      Block,
      Value,
      Type,
      Symbol,
      String,
      Integer,
      List,
    } ValueKind = Kind::Invalid;
    uint32_t ID = 0;
    std::string Text;
    llvm::SmallVector<uint32_t, 0> Elements;
  };
  struct ProcMacroParam {
    std::string MetaType;
    std::string Name;
  };
  using ProcMacroDef = ProcMacroDefinition;
  using MetaFunctionDef = MetaFunctionDefinition;
  llvm::StringMap<ProcMacroDef> ProcMacros;
  llvm::StringMap<MetaFunctionDef> MetaFunctions;
  llvm::StringMap<llvm::APInt> MetaFunctionCache;
  llvm::StringSet<> MetaFunctionActive;
  llvm::StringMap<ProcValue> ProcValueHandles;
  llvm::StringMap<semir::TypeId> TypeBindings;
  llvm::StringMap<semir::ConstantId> ConstBindings;
  llvm::StringMap<semir::FunctionId> InstantiationCache;
  unsigned InstantiationDepth = 0;
  TokenIndex DiagnosticToken;

  Impl(SourceManager &sourceManager, ParsedFile &parsed,
       DiagnosticEngine &diagnostics, SemaOptions options)
      : SourceManagerRef(sourceManager), Parsed(parsed),
        Diagnostics(diagnostics), Options(std::move(options)) {
    ConfigData.setTarget(Options.TargetTriple);
    ConfigData.setTargetFeatures(Options.TargetFeatures);
    for (const std::string &definition : Options.Config) {
      size_t equals = definition.find('=');
      if (equals == std::string::npos)
        ConfigData.define(definition);
      else
        ConfigData.define(llvm::StringRef(definition).take_front(equals),
                          llvm::StringRef(definition).drop_front(equals + 1));
    }
    Module.VoidType = Module.Types.addVoid();
    Module.LabelType = makeSimpleType(semir::TypeKind::Label);
    Module.TokenType = makeSimpleType(semir::TypeKind::Token);
    Module.MetadataType = makeSimpleType(semir::TypeKind::Metadata);
    Module.SourceFilename = Options.SourceFilename;
  }

  semir::TypeId makeSimpleType(semir::TypeKind kind) {
    semir::Type type;
    type.Kind = kind;
    return Module.Types.add(type);
  }

  SourceLocation location(TokenIndex index) const {
    return Parsed.Tokens.getLocation(index);
  }
  SourceRange range(NodeId node) const {
    return Parsed.Tree.getSourceRange(Parsed.Tokens, node);
  }
  llvm::StringRef spelling(TokenIndex index) const {
    return Parsed.Tokens.getSpelling(index);
  }

  void error(DiagnosticID id, TokenIndex index,
             llvm::ArrayRef<std::string> args = {}) {
    Diagnostics.report(id, location(index), args);
  }
  void error(DiagnosticID id, NodeId node,
             llvm::ArrayRef<std::string> args = {}) {
    Diagnostics.report(id, Parsed.Tree.getLocation(Parsed.Tokens, node), args);
  }

  bool expect(Cursor &cursor, TokenKind kind, llvm::StringRef what) {
    if (cursor.consume(kind))
      return true;
    Diagnostics.report(DiagnosticID::err_expected_token,
                       Parsed.Tokens.getLocation(cursor.getIndex()),
                       {what.str(), cursor.spelling().str()});
    return false;
  }

  void run();
  void prepareTypes();
  void prepareAttributeGroups();
  void collectCDeclarations();
  void validateCApi();
  llvm::Type *getCDataLLVMType(semir::TypeId type, llvm::LLVMContext &context,
                               llvm::DenseMap<uint32_t, llvm::Type *> &cache,
                               llvm::DenseSet<uint32_t> &active,
                               std::string &error);
  void prepareGlobals();
  void prepareFunctions();
  void prepareTemplates();
  void parseTemplateDefinition(NodeId node);
  void prepareProcMacros();
  void prepareMetaFunctions();
  void importMetaDefinitions();
  void parseMetaFunction(NodeId node);
  std::optional<llvm::APInt> evaluateMetaFunction(llvm::StringRef name,
                                                  TokenIndex location);
  std::optional<llvm::APInt>
  evaluateMetaFunctionJIT(const MetaFunctionDef &definition);
  void parseProcMacroDefinition(NodeId node);
  void executeProcMacro(llvm::StringRef name, Cursor &invocation,
                        semir::BlockId currentBlock, TokenIndex location);
  ProcValue evalProcArg(Cursor &cursor);
  ProcValue evalProcCall(llvm::StringRef name, Cursor &cursor);
  ProcValue toHandle(semir::TypeId type);

  semir::FunctionId instantiateTemplate(
      const TemplateDef &definition, llvm::ArrayRef<semir::TypeId> typeArgs,
      llvm::ArrayRef<semir::ConstantId> valueArgs, TokenIndex useLocation);
  void parseTemplateBody(const TemplateDef &definition,
                         semir::FunctionId functionId,
                         llvm::ArrayRef<std::string> paramNames);
  std::string typeMangling(semir::TypeId type) const;
  std::string templateMangling(const TemplateDef &definition,
                               llvm::ArrayRef<semir::TypeId> typeArgs,
                               llvm::ArrayRef<semir::ConstantId> valueArgs);

  void parseTypeBody(NodeId node);
  void parseGlobal(NodeId node);
  void parseFunctionBody(FunctionInfo &info);
  void parseFunctionHeader(NodeId node, FunctionInfo &info);
  void parseInstruction(NodeId node, const FunctionInfo &info,
                        semir::BlockId block);

  semir::TypeId parseType(Cursor &cursor, unsigned depth = 0);
  semir::TypeId parseTypeAtom(Cursor &cursor, unsigned depth);
  semir::ConstantId parseConstant(semir::TypeId type, Cursor &cursor,
                                  unsigned depth = 0);
  std::pair<semir::TypeId, semir::ConstantId>
  parseTypedConstant(Cursor &cursor, unsigned depth = 0);
  semir::ValueId parseValue(semir::TypeId type, Cursor &cursor,
                            unsigned depth = 0);
  std::pair<semir::TypeId, semir::ValueId> parseTypedValue(Cursor &cursor,
                                                           unsigned depth = 0);
  semir::ValueId makeConstantValue(semir::TypeId type,
                                   semir::ConstantId constant);
  semir::ValueId makeBlockValue(semir::BlockId block);
  semir::ValueId lookupValue(llvm::StringRef name, TokenIndex index,
                             semir::TypeId expected);
  semir::ValueId lookupGlobal(llvm::StringRef name, TokenIndex index,
                              semir::TypeId expected);
  semir::FunctionId getOrCreateFunction(llvm::StringRef name);
  semir::GlobalId getOrCreateGlobal(llvm::StringRef name);
  void parseAttributes(Cursor &cursor,
                       llvm::SmallVectorImpl<semir::AttributeId> &attrs,
                       bool stopAtBrace);
  semir::AttributeId parseSingleAttribute(Cursor &cursor);
  void parseLinkageAndVisibility(Cursor &cursor, semir::Linkage &linkage,
                                 semir::Visibility &visibility, bool &dsoLocal);
  bool parseFastMath(Cursor &cursor, uint16_t &flags);
  bool parseFastMathFlags(Cursor &cursor, uint16_t &flags);
  void prepareFastMathDefault();
  uint16_t parseInstructionFlags(Cursor &cursor);
  uint16_t parseAtomicOrdering(Cursor &cursor);
  uint32_t parseSyncScope(Cursor &cursor);
  llvm::StringRef parseGlobalName(Cursor &cursor);
  llvm::StringRef parseLocalName(Cursor &cursor);
  std::string parseString(Cursor &cursor);
  semir::ConstantId parseIntegerConstant(semir::TypeId type,
                                         llvm::StringRef spelling);
  semir::ConstantId parseFloatConstant(semir::TypeId type,
                                       llvm::StringRef spelling);
  std::pair<semir::TypeId, semir::ConstantId>
  parseAggregateConstant(semir::TypeId expected, Cursor &cursor,
                         unsigned depth);
  semir::Opcode parseOpcode(llvm::StringRef spelling) const;
  void prepareConstants();
  void prepareMetadata();
  void importDeclarations();
  void importCHeaders();
  void importCHeader(llvm::StringRef header, llvm::StringRef nameSpace);
  void importCDeclarations(CXTranslationUnit unit, llvm::StringRef nameSpace,
                           llvm::StringRef headerPath);
  void importCRecord(CXCursor cursor, llvm::StringRef nameSpace);
  void importCEnum(CXCursor cursor, llvm::StringRef nameSpace);
  void importCTypedef(CXCursor cursor, llvm::StringRef nameSpace);
  void importCVar(CXCursor cursor, llvm::StringRef nameSpace);
  void importCMacro(CXTranslationUnit unit, CXCursor cursor,
                    llvm::StringRef nameSpace);
  semir::TypeId convertCType(CXType type);
  enum class CAbiTarget { X86_64, AArch64, RISCV64, Other };
  struct CAbiPart {
    semir::TypeId Type;
    uint64_t Offset = 0;
  };
  struct CAbiInfo {
    semir::TypeId LogicalType;
    uint64_t Size = 0;
    uint64_t Align = 1;
    bool Aggregate = false;
    bool Supported = true;
    bool SRet = false;
    bool ByVal = false;
    bool AlignStack = false;
    semir::TypeId AbiReturn;
    uint64_t StorageSize = 0;
    llvm::SmallVector<CAbiPart, 0> ParamParts;
    llvm::SmallVector<CAbiPart, 0> ReturnParts;
  };
  CAbiTarget cAbiTarget() const;
  struct CAbiLeaf {
    CXType Type;
    uint64_t Offset = 0;
    uint64_t Size = 0;
  };
  bool collectCAbiLeaves(CXType type, uint64_t offset,
                         llvm::SmallVectorImpl<CAbiLeaf> &leaves,
                         unsigned depth = 0);
  CAbiInfo classifyCAggregate(CXType type, bool isReturn,
                              semir::TypeId logical = semir::TypeId());
  enum class CAbiClass : uint8_t {
    None,
    Integer,
    SSE,
    Memory,
  };
  struct CAbiClassInfo {
    llvm::SmallVector<CAbiClass, 2> Classes;
    llvm::SmallVector<uint32_t, 2> FloatCounts;
    llvm::SmallVector<uint32_t, 2> DoubleCounts;
    llvm::SmallVector<uint32_t, 2> Coverage;
    bool Unsupported = false;
  };
  void classifyCAbi(CXType type, uint64_t offset, CAbiClassInfo &info);
  void createCAbiWrapper(semir::FunctionId realFunction, semir::TypeId realType,
                         llvm::ArrayRef<semir::TypeId> logicalParams,
                         llvm::ArrayRef<CAbiInfo> parameterAbi,
                         CAbiInfo returnAbi, llvm::StringRef sourceName);
  bool isCAbiAggregate(semir::TypeId type) const;
  bool buildCAbiSource(semir::TypeId returnType,
                       llvm::ArrayRef<semir::TypeId> params,
                       std::string &source, std::string &error);
  bool classifyCAbiSignature(semir::TypeId returnType,
                             llvm::ArrayRef<semir::TypeId> params,
                             CAbiInfo &returnAbi,
                             llvm::SmallVectorImpl<CAbiInfo> &parameterAbi);
  semir::AttributeId makeCAbiExtensionAttribute(semir::TypeId type);
  semir::AttributeId makeCImportExtensionAttribute(CXType type, bool parameter);
  void addTargetExtensionAttributes(semir::Function &function);
  void createCExportWrapper(semir::FunctionId sourceId,
                            llvm::ArrayRef<CAbiInfo> parameterAbi,
                            CAbiInfo returnAbi);
  void createCExportWrappers();
  semir::TypeId importType(const semir::Module &source, semir::TypeId type,
                           llvm::DenseMap<uint32_t, semir::TypeId> &cache);
  void parseConst(NodeId node);
  void parseStaticAssert(NodeId node);
  uint64_t getTypeSize(semir::TypeId type) const;
  uint64_t getTypeAlign(semir::TypeId type) const;
  bool evaluateMetaPredicate(llvm::StringRef function, Cursor &cursor,
                             bool &condition);
  llvm::APInt parseMetaIntExpr(Cursor &cursor, unsigned width,
                               unsigned minPrecedence = 0);
  std::optional<semir::ConstantId> getConstValue(llvm::StringRef name) const;
  bool evaluateAssertion(Cursor &cursor);
  bool isTerminatorNode(NodeId node) const {
    return Parsed.Tree.getNodeKind(node) == NodeKind::Terminator;
  }
  void reportUnknownType(TokenIndex index, llvm::StringRef name) {
    error(DiagnosticID::err_unknown_type, index, {name.str()});
  }
  bool isAttributeKeyword(llvm::StringRef spelling) const;
  bool isEnabled(NodeId item) const;
  bool isInstructionEnabled(NodeId item) const;
  bool hasAttribute(NodeId item, llvm::StringRef name) const;
  std::string getAttributeString(NodeId item, llvm::StringRef name) const;
  llvm::SmallVector<std::string, 0>
  getAttributeStrings(NodeId item, llvm::StringRef name) const;
  void parseTargetAttribute(NodeId item, semir::Function &function);
  void validateTargetSettings(NodeId item, const semir::Function &function);
  bool validateInlineAsm(semir::TypeId functionType,
                         llvm::StringRef constraints, TokenIndex location);
  bool validateInlineAsmTarget(llvm::StringRef constraints,
                               TokenIndex location);
  void validateIntrinsicSignature(semir::TypeId functionType,
                                  llvm::StringRef name, TokenIndex location);
  void validateIntrinsicTarget(llvm::StringRef name, llvm::StringRef targetCPU,
                               llvm::StringRef targetFeatures,
                               TokenIndex location);
  std::string getEffectiveTriple() const;
  llvm::StringRef getFunctionTargetFeatures(const FunctionInfo &info) const;
  llvm::StringRef getFunctionTargetCPU(const FunctionInfo &info) const;
  bool evaluateAttributeRange(TokenIndex begin, TokenIndex end) const;
  bool isTypeKeyword(llvm::StringRef spelling) const;
  size_t getFixedParamCount(semir::TypeId functionType) const;
  void applyDefaultAttributes(semir::Function &function);
};

bool Sema::Impl::evaluateAttributeRange(TokenIndex begin,
                                        TokenIndex end) const {
  for (uint32_t i = begin.getRawEncoding(); i <= end.getRawEncoding(); ++i) {
    if (!Parsed.Tokens.getToken(TokenIndex(i)).is(TokenKind::Identifier) ||
        Parsed.Tokens.getSpelling(TokenIndex(i)) != "cfg")
      continue;
    uint32_t open = i + 1;
    if (open > end.getRawEncoding() ||
        !Parsed.Tokens.getToken(TokenIndex(open)).is(TokenKind::LParen))
      continue;
    unsigned depth = 1;
    std::string predicate;
    for (uint32_t j = open + 1; j <= end.getRawEncoding(); ++j) {
      const Token &token = Parsed.Tokens.getToken(TokenIndex(j));
      if (token.is(TokenKind::LParen))
        ++depth;
      else if (token.is(TokenKind::RParen)) {
        if (--depth == 0)
          break;
      } else if (!predicate.empty()) {
        predicate += ' ';
      }
      if (!token.is(TokenKind::LParen) && !token.is(TokenKind::RParen))
        predicate += Parsed.Tokens.getSpelling(TokenIndex(j)).str();
    }
    if (!ConfigData.evaluate(predicate))
      return false;
  }
  return true;
}

bool Sema::Impl::hasAttribute(NodeId item, llvm::StringRef name) const {
  uint32_t position = Parsed.Tree.getTokenIndex(item).getRawEncoding();
  while (position >= 2) {
    uint32_t close = position - 1;
    if (!Parsed.Tokens.getToken(TokenIndex(close)).is(TokenKind::RBracket))
      break;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      if (Parsed.Tokens.getToken(TokenIndex(open)).is(TokenKind::RBracket))
        ++depth;
      else if (Parsed.Tokens.getToken(TokenIndex(open))
                   .is(TokenKind::LBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 ||
        !Parsed.Tokens.getToken(TokenIndex(open - 1)).is(TokenKind::Hash))
      break;
    for (uint32_t i = open + 1; i < close; ++i)
      if (Parsed.Tokens.getSpelling(TokenIndex(i)) == name)
        return true;
    position = open - 1;
  }
  return false;
}

void Sema::Impl::parseTargetAttribute(NodeId item, semir::Function &function) {
  uint32_t position = Parsed.Tree.getTokenIndex(item).getRawEncoding();
  while (position >= 2) {
    uint32_t close = position - 1;
    if (!Parsed.Tokens.getToken(TokenIndex(close)).is(TokenKind::RBracket))
      break;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      if (Parsed.Tokens.getToken(TokenIndex(open)).is(TokenKind::RBracket))
        ++depth;
      else if (Parsed.Tokens.getToken(TokenIndex(open))
                   .is(TokenKind::LBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 ||
        !Parsed.Tokens.getToken(TokenIndex(open - 1)).is(TokenKind::Hash))
      break;
    uint32_t target = 0;
    for (uint32_t i = open + 1; i < close; ++i)
      if (Parsed.Tokens.getSpelling(TokenIndex(i)) == "target") {
        target = i;
        break;
      }
    if (target != 0) {
      Cursor cursor(Parsed.Tokens, TokenIndex(target + 1),
                    TokenIndex(close - 1));
      if (cursor.consume(TokenKind::LParen)) {
        while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
          std::string key = cursor.spelling().str();
          cursor.advance();
          if (!cursor.consume(TokenKind::Equal))
            break;
          if (key == "features") {
            std::string features;
            if (cursor.consume(TokenKind::LBracket)) {
              while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
                if (cursor.at(TokenKind::String)) {
                  if (!features.empty())
                    features += ',';
                  features += unquote(cursor.spelling());
                }
                cursor.advance();
              }
              cursor.consume(TokenKind::RBracket);
            }
            function.TargetFeatures = Module.Names.add(features);
          } else {
            std::string value;
            if (cursor.at(TokenKind::String))
              value = unquote(cursor.spelling());
            else
              value = cursor.spelling().str();
            cursor.advance();
            if (key == "cpu")
              function.TargetCpu = Module.Names.add(value);
            else if (key == "tune")
              function.TuneCpu = Module.Names.add(value);
            else
              error(DiagnosticID::err_target_attribute, item,
                    {"unknown target attribute key '" + key + "'"});
          }
          if (!cursor.consume(TokenKind::Comma))
            break;
        }
      }
    }
    position = open - 1;
  }
}

void Sema::Impl::validateTargetSettings(NodeId item,
                                        const semir::Function &function) {
  if (!function.TargetCpu.isValid() && !function.TargetFeatures.isValid() &&
      !function.TuneCpu.isValid())
    return;
  llvm::InitializeAllTargetInfos();
  llvm::InitializeAllTargetMCs();
  std::string triple = Options.TargetTriple;
  if (triple.empty())
    triple = llvm::sys::getDefaultTargetTriple();
  std::string lookupError;
  llvm::Triple tripleValue(triple);
  const llvm::Target *target =
      llvm::TargetRegistry::lookupTarget(tripleValue, lookupError);
  if (!target) {
    error(DiagnosticID::err_target_attribute, item,
          {"unknown target '" + triple + "'"});
    return;
  }
  std::string cpu = function.TargetCpu.isValid()
                        ? Module.Names.get(function.TargetCpu).str()
                        : "";
  std::string features = function.TargetFeatures.isValid()
                             ? Module.Names.get(function.TargetFeatures).str()
                             : "";
  std::string tune = function.TuneCpu.isValid()
                         ? Module.Names.get(function.TuneCpu).str()
                         : "";
  std::unique_ptr<llvm::MCSubtargetInfo> subtarget(
      target->createMCSubtargetInfo(tripleValue, "", ""));
  if (!subtarget) {
    error(DiagnosticID::err_target_attribute, item,
          {"cannot validate target settings"});
    return;
  }
  if (!cpu.empty() && !subtarget->isCPUStringValid(cpu))
    error(DiagnosticID::err_target_attribute, item,
          {"unknown target CPU '" + cpu + "'"});
  if (!tune.empty() && !subtarget->isCPUStringValid(tune))
    error(DiagnosticID::err_target_attribute, item,
          {"unknown tune CPU '" + tune + "'"});
  llvm::ArrayRef<llvm::SubtargetFeatureKV> available =
      subtarget->getAllProcessorFeatures();
  llvm::SmallVector<llvm::StringRef, 8> featureList;
  llvm::StringRef(features).split(featureList, ',');
  for (llvm::StringRef feature : featureList) {
    feature = feature.trim();
    if (feature.empty())
      continue;
    if (feature[0] == '+' || feature[0] == '-')
      feature = feature.drop_front();
    bool known = false;
    for (const llvm::SubtargetFeatureKV &entry : available)
      if (llvm::StringRef(entry.key()) == feature) {
        known = true;
        break;
      }
    if (!known) {
      error(DiagnosticID::err_target_attribute, item,
            {"unknown target feature '" + feature.str() + "'"});
      break;
    }
  }
}

std::string Sema::Impl::getAttributeString(NodeId item,
                                           llvm::StringRef name) const {
  uint32_t position = Parsed.Tree.getTokenIndex(item).getRawEncoding();
  while (position >= 2) {
    uint32_t close = position - 1;
    if (!Parsed.Tokens.getToken(TokenIndex(close)).is(TokenKind::RBracket))
      break;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      if (Parsed.Tokens.getToken(TokenIndex(open)).is(TokenKind::RBracket))
        ++depth;
      else if (Parsed.Tokens.getToken(TokenIndex(open))
                   .is(TokenKind::LBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 ||
        !Parsed.Tokens.getToken(TokenIndex(open - 1)).is(TokenKind::Hash))
      break;
    for (uint32_t i = open + 1; i < close; ++i) {
      if (Parsed.Tokens.getSpelling(TokenIndex(i)) != name)
        continue;
      uint32_t value = i + 1;
      if (value < close &&
          Parsed.Tokens.getToken(TokenIndex(value)).is(TokenKind::LParen)) {
        ++value;
        if (value < close &&
            Parsed.Tokens.getToken(TokenIndex(value)).is(TokenKind::String))
          return unquote(Parsed.Tokens.getSpelling(TokenIndex(value)));
      }
      return name.str();
    }
    position = open - 1;
  }
  return {};
}

llvm::SmallVector<std::string, 0>
Sema::Impl::getAttributeStrings(NodeId item, llvm::StringRef name) const {
  llvm::SmallVector<std::string, 0> values;
  uint32_t position = Parsed.Tree.getTokenIndex(item).getRawEncoding();
  while (position >= 2) {
    uint32_t close = position - 1;
    if (!Parsed.Tokens.getToken(TokenIndex(close)).is(TokenKind::RBracket))
      break;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      if (Parsed.Tokens.getToken(TokenIndex(open)).is(TokenKind::RBracket))
        ++depth;
      else if (Parsed.Tokens.getToken(TokenIndex(open))
                   .is(TokenKind::LBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 ||
        !Parsed.Tokens.getToken(TokenIndex(open - 1)).is(TokenKind::Hash))
      break;
    for (uint32_t i = open + 1; i < close; ++i) {
      if (Parsed.Tokens.getSpelling(TokenIndex(i)) != name)
        continue;
      uint32_t value = i + 1;
      if (value < close &&
          Parsed.Tokens.getToken(TokenIndex(value)).is(TokenKind::LParen)) {
        ++value;
        if (value < close &&
            Parsed.Tokens.getToken(TokenIndex(value)).is(TokenKind::String)) {
          values.push_back(
              unquote(Parsed.Tokens.getSpelling(TokenIndex(value))));
          continue;
        }
      }
      values.push_back(name.str());
    }
    position = open - 1;
  }
  return values;
}

bool Sema::Impl::isInstructionEnabled(NodeId item) const {
  uint32_t position = Parsed.Tree.getTokenIndex(item).getRawEncoding();
  uint32_t end = Parsed.Tree.getEndTokenIndex(item).getRawEncoding();
  while (position <= end &&
         Parsed.Tokens.getToken(TokenIndex(position)).is(TokenKind::Hash) &&
         position + 1 <= end &&
         Parsed.Tokens.getToken(TokenIndex(position + 1))
             .is(TokenKind::LBracket)) {
    unsigned depth = 0;
    uint32_t close = position + 1;
    for (; close <= end; ++close) {
      if (Parsed.Tokens.getToken(TokenIndex(close)).is(TokenKind::LBracket))
        ++depth;
      else if (Parsed.Tokens.getToken(TokenIndex(close))
                   .is(TokenKind::RBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (close > end)
      break;
    if (!evaluateAttributeRange(TokenIndex(position + 2),
                                TokenIndex(close - 1)))
      return false;
    position = close + 1;
  }
  return true;
}

bool Sema::Impl::isEnabled(NodeId item) const {
  uint32_t position = Parsed.Tree.getTokenIndex(item).getRawEncoding();
  llvm::SmallVector<std::pair<uint32_t, uint32_t>, 2> ranges;
  while (position >= 2) {
    uint32_t close = position - 1;
    if (!Parsed.Tokens.getToken(TokenIndex(close)).is(TokenKind::RBracket))
      break;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      if (Parsed.Tokens.getToken(TokenIndex(open)).is(TokenKind::RBracket))
        ++depth;
      else if (Parsed.Tokens.getToken(TokenIndex(open))
                   .is(TokenKind::LBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 || open < 1)
      break;
    if (!Parsed.Tokens.getToken(TokenIndex(open - 1)).is(TokenKind::Hash))
      break;
    ranges.push_back({open + 1, close - 1});
    position = open - 1;
  }
  for (auto range : ranges) {
    if (!evaluateAttributeRange(TokenIndex(range.first),
                                TokenIndex(range.second)))
      return false;
  }
  return true;
}

void Sema::Impl::run() {
  prepareTypes();
  bool hasCHeader = false;
  llvm::StringSet<> cIncludes;
  for (NodeId item : Parsed.Items) {
    if (!isEnabled(item))
      continue;
    llvm::SmallVector<std::string, 0> headers =
        getAttributeStrings(item, "c_header");
    if (headers.size() > 1 || (headers.size() == 1 && hasCHeader)) {
      error(DiagnosticID::err_duplicate_attribute, item, {"c_header"});
    } else if (!headers.empty()) {
      std::string header = headers.front();
      bool invalid = header.empty() || header == "c_header" ||
                     header.find('/') != std::string::npos ||
                     header.find('\\') != std::string::npos || header == "." ||
                     header == "..";
      if (invalid) {
        error(DiagnosticID::err_invalid_attribute, item,
              {"#[c_header] requires a file name without directory "
               "components"});
      } else {
        Module.CHeaderName = header;
        hasCHeader = true;
      }
    }
    for (const std::string &include : getAttributeStrings(item, "c_include")) {
      bool quoted = include.size() >= 2 &&
                    ((include.front() == '<' && include.back() == '>') ||
                     (include.front() == '"' && include.back() == '"'));
      if (include.empty() || include == "c_include" || !quoted) {
        error(DiagnosticID::err_invalid_attribute, item,
              {"#[c_include] requires a quoted or angled include name"});
      } else if (cIncludes.insert(include).second) {
        Module.CIncludes.push_back(Module.Names.add(include));
      }
    }
  }
  prepareAttributeGroups();
  collectCDeclarations();
  importCHeaders();
  importDeclarations();
  prepareTemplates();
  prepareProcMacros();
  prepareMetaFunctions();
  importMetaDefinitions();
  prepareConstants();
  prepareMetadata();
  prepareFastMathDefault();
  prepareFunctions();
  prepareGlobals();

  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) == NodeKind::MetaTemplate &&
        isEnabled(item) && hasAttribute(item, "c_export")) {
      error(DiagnosticID::err_c_abi, item,
            {"templates cannot be exported directly; provide a concrete "
             "wrapper function"});
    }
    if (Parsed.Tree.getNodeKind(item) != NodeKind::MetaItem)
      continue;
    if (!isEnabled(item))
      continue;
    Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(item),
                  Parsed.Tree.getEndTokenIndex(item));
    if (cursor.at(TokenKind::GlobalName) &&
        cursor.peek(1).Kind == TokenKind::Exclaim) {
      std::string name = stripSigil(cursor.spelling());
      cursor.advance(2);
      executeProcMacro(name, cursor, semir::BlockId(), cursor.getIndex());
    }
  }

  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) == NodeKind::MetaStaticAssert &&
        isEnabled(item))
      parseStaticAssert(item);
  }

  for (NodeId node : TypeDefinitionNodes)
    parseTypeBody(node);
  validateCApi();
  for (FunctionInfo &info : FunctionInfos) {
    if (info.HasBody)
      parseFunctionBody(info);
  }
  createCExportWrappers();

  // Named module asm items are kept as source-order strings for lowering.
  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) != NodeKind::ModuleAsm)
      continue;
    NodeKind kind = Parsed.Tree.getNodeKind(item);
    (void)kind;
    TokenIndex start = Parsed.Tree.getTokenIndex(item);
    TokenIndex end = Parsed.Tree.getEndTokenIndex(item);
    for (TokenIndex i = start; i.getRawEncoding() <= end.getRawEncoding();
         i = TokenIndex(i.getRawEncoding() + 1)) {
      if (Parsed.Tokens.getToken(i).Kind == TokenKind::String) {
        Module.ModuleAsm.push_back(
            Module.Names.add(unquote(Parsed.Tokens.getSpelling(i))));
        break;
      }
    }
  }

  llvm::SmallVector<llvm::StringRef, 0> metaNames;
  for (const auto &entry : Templates)
    metaNames.push_back(entry.getKey());
  llvm::sort(metaNames);
  for (llvm::StringRef name : metaNames)
    Module.MetaItems.push_back(
        {Module.Names.add(name), semir::MetaItemKind::Template});
  metaNames.clear();
  for (const auto &entry : MetaFunctions)
    if (entry.getValue().Tokens == &Parsed.Tokens)
      metaNames.push_back(entry.getKey());
  llvm::sort(metaNames);
  for (llvm::StringRef name : metaNames)
    Module.MetaItems.push_back(
        {Module.Names.add(name), semir::MetaItemKind::MetaFunction});
  metaNames.clear();
  for (const auto &entry : ProcMacros)
    if (entry.getValue().Tokens == &Parsed.Tokens)
      metaNames.push_back(entry.getKey());
  llvm::sort(metaNames);
  for (llvm::StringRef name : metaNames)
    Module.MetaItems.push_back(
        {Module.Names.add(name), semir::MetaItemKind::ProcMacro});
}

void Sema::Impl::prepareTypes() {
  // Register named types first so recursive definitions can refer to

  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) != NodeKind::TypeDefinition)
      continue;
    if (!isEnabled(item))
      continue;
    TypeDefinitionNodes.push_back(item);
    TokenIndex nameIndex = Parsed.Tree.getTokenIndex(item);
    std::string name = stripSigil(spelling(nameIndex));
    if (NamedTypes.count(name)) {
      error(DiagnosticID::err_duplicate_definition, nameIndex, {name});
      continue;
    }
    semir::NameId nameId = Module.Names.add(name);
    semir::TypeId typeId = Module.Types.addNamedStruct(nameId);
    NamedTypes[name] = typeId;
    Module.ExportedTypes.push_back({nameId, typeId});
  }
}

void Sema::Impl::prepareAttributeGroups() {
  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) != NodeKind::AttributeGroup)
      continue;
    if (!isEnabled(item))
      continue;
    Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(item),
                  Parsed.Tree.getEndTokenIndex(item));
    // attributes #N = { ... }
    cursor.advance();
    if (!cursor.at(TokenKind::AttrGroup))
      continue;
    unsigned group = 0;
    llvm::StringRef number = cursor.spelling().drop_front();
    if (number.getAsInteger(10, group)) {
      error(DiagnosticID::err_invalid_attribute, cursor.getIndex(),
            {"malformed attribute group"});
      continue;
    }
    cursor.advance();
    cursor.consume(TokenKind::Equal);
    if (!cursor.at(TokenKind::LBrace))
      continue;
    cursor.advance();
    llvm::SmallVector<semir::AttributeId, 0> attrs;
    parseAttributes(cursor, attrs, true);
    AttributeGroups[group] = std::move(attrs);
  }
}

void Sema::Impl::collectCDeclarations() {
  CRecords.clear();
  CEnums.clear();
  CTypedefs.clear();
  llvm::StringMap<std::string> typeNames;

  auto primitive = [](llvm::StringRef spelling, std::string &base) {
    if (spelling == "i8")
      base = "int8_t";
    else if (spelling == "i16")
      base = "int16_t";
    else if (spelling == "i32")
      base = "int32_t";
    else if (spelling == "i64")
      base = "int64_t";
    else if (spelling == "u8")
      base = "uint8_t";
    else if (spelling == "u16")
      base = "uint16_t";
    else if (spelling == "u32")
      base = "uint32_t";
    else if (spelling == "u64")
      base = "uint64_t";
    else if (spelling == "f32")
      base = "float";
    else if (spelling == "f64")
      base = "double";
    else if (spelling == "bool")
      base = "_Bool";
    else if (spelling == "char")
      base = "char";
    else if (spelling == "uchar")
      base = "unsigned char";
    else if (spelling == "void")
      base = "void";
    else if (spelling == "usize")
      base = "uintptr_t";
    else if (spelling == "isize")
      base = "intptr_t";
    else
      return false;
    return true;
  };

  auto declaration = [](const CFieldInfo &type, llvm::StringRef name) {
    std::string result = type.Base;
    result += ' ';
    result += type.Prefix;
    result += name;
    result += type.Suffix;
    return result;
  };

  std::function<bool(uint32_t &, uint32_t, CFieldInfo &)> parseCType;
  parseCType = [&](uint32_t &cursor, uint32_t limit,
                   CFieldInfo &result) -> bool {
    if (cursor >= limit)
      return false;
    llvm::StringRef spelling = Parsed.Tokens.getSpelling(TokenIndex(cursor));
    if (spelling == "ptr") {
      ++cursor;
      if (cursor < limit &&
          Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::Less)) {
        ++cursor;
        CFieldInfo inner;
        if (!parseCType(cursor, limit, inner) || cursor >= limit ||
            !Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::Greater))
          return false;
        ++cursor;
        result.Base = inner.Base;
        result.Prefix = inner.Prefix + "*";
        result.Suffix = inner.Suffix;
      } else {
        result.Base = "void";
        result.Prefix = "*";
      }
      return true;
    }
    if (spelling == "[") {
      ++cursor;
      if (cursor >= limit ||
          !Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::Integer))
        return false;
      llvm::StringRef count = Parsed.Tokens.getSpelling(TokenIndex(cursor++));
      if (cursor >= limit ||
          Parsed.Tokens.getSpelling(TokenIndex(cursor)) != "x")
        return false;
      ++cursor;
      CFieldInfo inner;
      if (!parseCType(cursor, limit, inner) || cursor >= limit ||
          !Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::RBracket))
        return false;
      ++cursor;
      result.Base = inner.Base;
      result.Prefix = inner.Prefix;
      result.Suffix = ("[" + count + "]" + llvm::StringRef(inner.Suffix)).str();
      return true;
    }
    if (spelling == "struct" || spelling == "union" || spelling == "enum") {
      if (cursor + 1 >= limit || !Parsed.Tokens.getToken(TokenIndex(cursor + 1))
                                      .is(TokenKind::Identifier))
        return false;
      result.Base =
          (spelling + " " + Parsed.Tokens.getSpelling(TokenIndex(cursor + 1)))
              .str();
      cursor += 2;
      return true;
    }
    if (primitive(spelling, result.Base)) {
      ++cursor;
      return true;
    }
    if (!Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::Identifier))
      return false;
    result.Base = spelling.starts_with("%") ? spelling.drop_front().str()
                                            : spelling.str();
    ++cursor;
    return true;
  };

  auto parseTypeName = [&](uint32_t cursor, uint32_t limit,
                           llvm::StringRef attribute, NodeId item,
                           std::string &name) -> bool {
    if (cursor >= limit ||
        !Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::LParen))
      return false;
    ++cursor;
    if (cursor >= limit ||
        !Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::String)) {
      error(DiagnosticID::err_invalid_attribute, item,
            {("#" + attribute + " requires a string C name").str()});
      return false;
    }
    name = unquote(Parsed.Tokens.getSpelling(TokenIndex(cursor)));
    return true;
  };

  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) != NodeKind::TypeDefinition)
      continue;
    if (!isEnabled(item))
      continue;
    uint32_t position = Parsed.Tree.getTokenIndex(item).getRawEncoding();
    if (position == 0)
      continue;
    uint32_t close = position - 1;
    if (!Parsed.Tokens.getToken(TokenIndex(close)).is(TokenKind::RBracket))
      continue;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      if (Parsed.Tokens.getToken(TokenIndex(open)).is(TokenKind::RBracket))
        ++depth;
      else if (Parsed.Tokens.getToken(TokenIndex(open))
                   .is(TokenKind::LBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 || close <= open)
      continue;
    uint32_t limit = close;
    std::string targetName =
        stripSigil(Parsed.Tokens.getSpelling(TokenIndex(position)));

    for (const char *attributeName :
         {"c_struct", "c_union", "c_enum", "c_typedef"}) {
      if (!hasAttribute(item, attributeName))
        continue;
      uint32_t cursor = open + 1;
      while (cursor < limit &&
             Parsed.Tokens.getSpelling(TokenIndex(cursor)) != attributeName)
        ++cursor;
      if (cursor + 2 >= limit)
        continue;
      std::string name;
      if (!parseTypeName(cursor + 1, limit, attributeName, item, name))
        continue;
      cursor += 3;
      if (!isValidCName(name)) {
        error(DiagnosticID::err_c_abi, item, {"invalid C name '" + name + "'"});
        continue;
      }
      auto existing = typeNames.find(name);
      if (existing != typeNames.end()) {
        error(DiagnosticID::err_duplicate_definition, item, {name});
        continue;
      }
      typeNames[name] = targetName;
      Module.CTypeNames[targetName] =
          llvm::StringRef(attributeName) == "c_enum" ? "enum " + name : name;
      if (llvm::StringRef(attributeName) != "c_enum")
        CIdentifierNames[name] = cNameKind(attributeName);

      if (llvm::StringRef(attributeName) == "c_typedef") {
        if (cursor < limit &&
            Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::Comma))
          ++cursor;
        CFieldInfo type;
        if (!parseCType(cursor, limit, type)) {
          error(DiagnosticID::err_invalid_attribute, item,
                {"invalid c_typedef type"});
          continue;
        }
        Module.CDeclarations.push_back("typedef " + declaration(type, name) +
                                       ";");
        CTypedefs.push_back({item, name, targetName, std::move(type)});
        continue;
      }

      while (cursor < limit &&
             !Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::LBrace))
        ++cursor;
      if (cursor >= limit) {
        error(DiagnosticID::err_invalid_attribute, item,
              {("#" + llvm::Twine(attributeName) + " requires a field list")
                   .str()});
        continue;
      }
      ++cursor;

      if (llvm::StringRef(attributeName) == "c_enum") {
        CEnumInfo info;
        info.Node = item;
        info.Name = name;
        info.Target = targetName;
        std::string output = "enum " + name + " {";
        bool first = true;
        llvm::StringSet<> memberNames;
        while (
            cursor < limit &&
            !Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::RBrace)) {
          if (!Parsed.Tokens.getToken(TokenIndex(cursor))
                   .is(TokenKind::Identifier)) {
            ++cursor;
            continue;
          }
          CEnumMember member;
          member.Name = Parsed.Tokens.getSpelling(TokenIndex(cursor)).str();
          ++cursor;
          if (!isValidCName(member.Name)) {
            error(DiagnosticID::err_c_abi, item,
                  {"invalid C enumerator name '" + member.Name + "'"});
          } else if (!memberNames.insert(member.Name).second) {
            error(DiagnosticID::err_duplicate_definition, item, {member.Name});
          } else if (auto clash = CIdentifierNames.find(member.Name);
                     clash != CIdentifierNames.end()) {
            error(DiagnosticID::err_c_abi, item,
                  {"C name '" + member.Name + "' is already used by " +
                   clash->second});
          } else {
            CIdentifierNames[member.Name] = "a C enumerator";
          }
          std::string valueText;
          if (cursor < limit &&
              Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::Equal)) {
            ++cursor;
            bool negative = false;
            if (cursor < limit && Parsed.Tokens.getToken(TokenIndex(cursor))
                                      .is(TokenKind::Minus)) {
              negative = true;
              ++cursor;
            }
            if (cursor < limit && Parsed.Tokens.getToken(TokenIndex(cursor))
                                      .is(TokenKind::Integer)) {
              llvm::StringRef digits =
                  Parsed.Tokens.getSpelling(TokenIndex(cursor));
              uint64_t magnitude = 0;
              if (digits.getAsInteger(0, magnitude)) {
                error(DiagnosticID::err_c_abi, item,
                      {"invalid C enum value '" + digits.str() + "'"});
              } else {
                int64_t value = static_cast<int64_t>(magnitude);
                if (negative)
                  value = -value;
                member.Value = value;
                valueText = (negative ? "-" : "") + digits.str();
              }
              ++cursor;
            } else {
              error(DiagnosticID::err_c_abi, item,
                    {"C enum values must be integer literals"});
            }
          }
          if (!first)
            output += ", ";
          output += member.Name;
          if (!valueText.empty())
            output += " = " + valueText;
          first = false;
          info.Members.push_back(std::move(member));
          if (cursor < limit &&
              Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::Comma))
            ++cursor;
        }
        if (cursor >= limit) {
          error(DiagnosticID::err_invalid_attribute, item,
                {"unterminated c_enum field list"});
          continue;
        }
        output += "};";
        Module.CDeclarations.push_back(std::move(output));
        CEnums.push_back(std::move(info));
        continue;
      }

      CRecordInfo info;
      info.Node = item;
      info.Name = name;
      info.Target = targetName;
      info.Union = llvm::StringRef(attributeName) == "c_union";
      std::string output = "typedef ";
      output += info.Union ? "union " : "struct ";
      output += name + " {";
      llvm::StringSet<> fieldNames;
      while (
          cursor < limit &&
          !Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::RBrace)) {
        if (!Parsed.Tokens.getToken(TokenIndex(cursor))
                 .is(TokenKind::Identifier)) {
          ++cursor;
          continue;
        }
        CFieldInfo field;
        field.Name = Parsed.Tokens.getSpelling(TokenIndex(cursor)).str();
        ++cursor;
        if (!isValidCName(field.Name)) {
          error(DiagnosticID::err_c_abi, item,
                {"invalid C field name '" + field.Name + "'"});
        } else if (!fieldNames.insert(field.Name).second) {
          error(DiagnosticID::err_duplicate_definition, item, {field.Name});
        }
        if (cursor >= limit ||
            !Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::Colon)) {
          error(DiagnosticID::err_invalid_attribute, item,
                {"expected ':' after C field name '" + field.Name + "'"});
          continue;
        }
        ++cursor;
        if (!parseCType(cursor, limit, field)) {
          error(DiagnosticID::err_invalid_attribute, item,
                {"invalid C type for field '" + field.Name + "'"});
          break;
        }
        if (cursor < limit &&
            Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::At)) {
          ++cursor;
          unsigned bits = 0;
          if (cursor >= limit ||
              !Parsed.Tokens.getToken(TokenIndex(cursor))
                   .is(TokenKind::Integer) ||
              Parsed.Tokens.getSpelling(TokenIndex(cursor))
                  .getAsInteger(10, bits) ||
              bits == 0) {
            error(DiagnosticID::err_c_abi, item,
                  {"invalid bitfield width for field '" + field.Name + "'"});
          } else {
            field.BitWidth = bits;
          }
          ++cursor;
        }
        output += " " + declaration(field, field.Name);
        if (field.BitWidth)
          output += " : " + llvm::Twine(*field.BitWidth).str();
        output += ";";
        info.Fields.push_back(std::move(field));
        if (cursor < limit &&
            Parsed.Tokens.getToken(TokenIndex(cursor)).is(TokenKind::Comma))
          ++cursor;
      }
      if (cursor >= limit) {
        error(DiagnosticID::err_invalid_attribute, item,
              {"unterminated C record field list"});
        continue;
      }
      output += "} " + name + ";";
      Module.CDeclarations.push_back(std::move(output));
      if (llvm::StringRef(attributeName) == "c_union") {
        // Unions and structs share validation, but the C tag differs.
      }
      CRecords.push_back(std::move(info));
    }
  }
}

void Sema::Impl::validateIntrinsicSignature(semir::TypeId functionType,
                                            llvm::StringRef name,
                                            TokenIndex location) {
  llvm::Intrinsic::ID id = llvm::Intrinsic::lookupIntrinsicID(name);
  if (id == llvm::Intrinsic::not_intrinsic)
    return;
  const semir::Type &record = Module.Types.get(functionType);
  if (record.Kind != semir::TypeKind::Function)
    return;
  llvm::LLVMContext context;
  llvm::DenseMap<uint32_t, llvm::Type *> cache;
  llvm::DenseSet<uint32_t> active;
  std::string typeError;
  llvm::Type *result = getCDataLLVMType(semir::TypeId(record.Data0), context,
                                        cache, active, typeError);
  if (!result)
    return;
  llvm::SmallVector<llvm::Type *, 8> parameters;
  for (semir::TypeId parameter :
       Module.Types.getTypeList(record.Data1, record.Data2)) {
    llvm::Type *type =
        getCDataLLVMType(parameter, context, cache, active, typeError);
    if (!type)
      return;
    parameters.push_back(type);
  }
  auto *signature =
      llvm::FunctionType::get(result, parameters, (record.Flags & 1) != 0);
  llvm::SmallVector<llvm::Type *, 4> overloadTypes;
  std::string signatureError;
  llvm::raw_string_ostream stream(signatureError);
  if (!llvm::Intrinsic::isSignatureValid(id, signature, overloadTypes,
                                         stream)) {
    stream.flush();
    error(DiagnosticID::err_invalid_intrinsic, location,
          {name.str() + ": " + signatureError});
  }
}

std::string Sema::Impl::getEffectiveTriple() const {
  if (!Options.TargetTriple.empty())
    return Options.TargetTriple;
  return llvm::sys::getDefaultTargetTriple();
}

llvm::StringRef
Sema::Impl::getFunctionTargetFeatures(const FunctionInfo &info) const {
  if (info.ID.isValid()) {
    const semir::Function &function =
        Module.Functions[info.ID.getRawEncoding()];
    if (function.TargetFeatures.isValid())
      return Module.Names.get(function.TargetFeatures);
  }
  return Options.TargetFeatures;
}

llvm::StringRef
Sema::Impl::getFunctionTargetCPU(const FunctionInfo &info) const {
  if (info.ID.isValid()) {
    const semir::Function &function =
        Module.Functions[info.ID.getRawEncoding()];
    if (function.TargetCpu.isValid())
      return Module.Names.get(function.TargetCpu);
  }
  return Options.TargetCPU;
}

void Sema::Impl::validateIntrinsicTarget(llvm::StringRef name,
                                         llvm::StringRef targetCPU,
                                         llvm::StringRef targetFeatures,
                                         TokenIndex location) {
  llvm::Intrinsic::ID id = llvm::Intrinsic::lookupIntrinsicID(name);
  if (id == llvm::Intrinsic::not_intrinsic ||
      !llvm::Intrinsic::isTargetIntrinsic(id))
    return;

  std::string tripleText = getEffectiveTriple();
  llvm::Triple triple(tripleText);
  bool knownTarget = false;
  bool available = false;
  size_t featureOffset = 0;
  llvm::StringRef arch;
  auto select = [&](llvm::StringRef prefix, llvm::StringRef archName,
                    bool archMatches) {
    if (!name.starts_with(prefix))
      return false;
    knownTarget = true;
    available = archMatches;
    featureOffset = prefix.size();
    arch = archName;
    return true;
  };
  if (!select("llvm.x86.", "x86", triple.isX86()) &&
      !select("llvm.aarch64.", "aarch64", triple.isAArch64()) &&
      !select("llvm.arm.", "arm", triple.isARM()) &&
      !select("llvm.riscv.", "riscv", triple.isRISCV()) &&
      !select("llvm.amdgcn.", "amdgcn", triple.isAMDGCN()) &&
      !select("llvm.nvvm.", "nvvm", triple.isNVPTX()) &&
      !select("llvm.ppc.", "ppc", triple.isPPC()) &&
      !select("llvm.s390.", "s390", triple.isSystemZ()) &&
      !select("llvm.mips.", "mips", triple.isMIPS()) &&
      !select("llvm.wasm.", "wasm", triple.isWasm()) &&
      !select("llvm.loongarch.", "loongarch", triple.isLoongArch()) &&
      !select("llvm.hexagon.", "hexagon",
              triple.getArch() == llvm::Triple::hexagon) &&
      !select("llvm.ve.", "ve", triple.isVE()) &&
      !select("llvm.spirv.", "spirv", triple.isSPIRV()) &&
      !select("llvm.spv.", "spirv", triple.isSPIRV())) {
    knownTarget = true;
  }
  if (!knownTarget)
    return;
  if (!available) {
    error(DiagnosticID::err_invalid_intrinsic, location,
          {name.str() + " is not available for target " + tripleText});
    return;
  }

  llvm::InitializeAllTargetInfos();
  llvm::InitializeAllTargetMCs();
  std::string lookupError;
  const llvm::Target *target =
      llvm::TargetRegistry::lookupTarget(triple, lookupError);
  if (!target)
    return;
  std::unique_ptr<llvm::MCSubtargetInfo> subtarget(
      target->createMCSubtargetInfo(triple, targetCPU, targetFeatures));
  if (!subtarget)
    return;

  llvm::StringSet<> features;
  for (const llvm::SubtargetFeatureKV &feature :
       subtarget->getAllProcessorFeatures())
    features.insert(feature.key());

  bool checkedFeature = false;
  llvm::StringRef components = name.drop_front(featureOffset);
  while (!components.empty()) {
    auto [component, rest] = components.split('.');
    components = rest;
    llvm::StringRef feature = component;
    if (component == "avx512")
      feature = "avx512f";
    else if (component == "avx10")
      feature = "avx10.1";
    else if (component == "sse41")
      feature = "sse4.1";
    else if (component == "sse42")
      feature = "sse4.2";
    if (!features.contains(feature))
      continue;
    checkedFeature = true;
    if (!subtarget->checkFeatures(("+" + feature).str())) {
      error(DiagnosticID::err_invalid_intrinsic, location,
            {name.str() + " requires target feature '" + feature.str() +
             "' in function target features"});
      return;
    }
  }

  for (llvm::StringRef feature : explicitIntrinsicFeatures(name, arch)) {
    if (!features.contains(feature))
      continue;
    checkedFeature = true;
    if (!subtarget->checkFeatures(("+" + feature).str())) {
      error(DiagnosticID::err_invalid_intrinsic, location,
            {name.str() + " requires target feature '" + feature.str() +
             "' in function target features"});
      return;
    }
  }

  if (arch == "mips") {
    // MIPS target intrinsics are DSP or MSA operations. Their names use
    // instruction mnemonics rather than extension names, so accept them when
    // either extension (or a later DSP revision) is enabled.
    checkedFeature = true;
    if (!subtarget->checkFeatures("+msa") &&
        !subtarget->checkFeatures("+dsp") &&
        !subtarget->checkFeatures("+dspr2") &&
        !subtarget->checkFeatures("+dspr3")) {
      error(DiagnosticID::err_invalid_intrinsic, location,
            {name.str() + " requires a MIPS MSA or DSP target feature"});
      return;
    }
  }

  if (arch == "amdgcn") {
    // AMDGPU intrinsics are selected by the GPU ISA rather than a single
    // feature. Require at least one enabled gfx feature so a function that
    // declares no target settings cannot use target intrinsics unchecked.
    checkedFeature = true;
    bool anyISA = false;
    for (const auto &entry : features) {
      llvm::StringRef feature = entry.getKey();
      if (!feature.starts_with("gfx"))
        continue;
      if (subtarget->checkFeatures(("+" + feature).str())) {
        anyISA = true;
        break;
      }
    }
    if (!anyISA) {
      error(DiagnosticID::err_invalid_intrinsic, location,
            {name.str() + " requires an AMDGPU ISA target feature"});
      return;
    }
  }

  // RISC-V target intrinsics are extension-specific, and most names do not
  // contain the extension token. Reject ones without a known requirement
  // instead of silently accepting unverifiable feature use.
  if (arch == "riscv" && !checkedFeature) {
    error(DiagnosticID::err_invalid_intrinsic, location,
          {name.str() + " has no known RISC-V target feature requirement"});
    return;
  }

  // SPIR-V intrinsics encode SPIR-V capabilities, which are not represented
  // as LLVM function target features. Rejecting them is the only conservative
  // choice until the dialect models those capabilities explicitly.
  if (arch == "spirv") {
    error(DiagnosticID::err_invalid_intrinsic, location,
          {name.str() + " cannot be verified against function target "
                        "features"});
  }
}

bool Sema::Impl::validateInlineAsmTarget(llvm::StringRef constraints,
                                         TokenIndex location) {
  if (constraints.empty())
    return true;
  auto parsed = llvm::InlineAsm::ParseConstraints(constraints);
  if (parsed.empty())
    return true;

  std::string tripleText = getEffectiveTriple();
  llvm::Triple triple(tripleText);
  clang::DiagnosticOptions diagnosticOptions;
  llvm::IntrusiveRefCntPtr<clang::DiagnosticIDs> diagnosticIDs(
      new clang::DiagnosticIDs());
  clang::DiagnosticsEngine diagnostics(diagnosticIDs, diagnosticOptions,
                                       nullptr, false);
  clang::TargetOptions targetOptions;
  targetOptions.Triple = tripleText;
  std::unique_ptr<clang::TargetInfo> target(
      clang::targets::AllocateTarget(triple, targetOptions));
  if (!target)
    return true;

  auto validRegister = [&](llvm::StringRef code) {
    if (!code.starts_with("{") || !code.ends_with("}"))
      return true;
    llvm::StringRef name = code.drop_front().drop_back();
    if (name == "memory" || name == "dirflag" || name == "fpsr" ||
        name == "flags" || name == "cc")
      return true;
    return target->isValidGCCRegisterName(name);
  };

  llvm::SmallVector<clang::TargetInfo::ConstraintInfo, 4> outputs;
  for (const llvm::InlineAsm::ConstraintInfo &info : parsed) {
    if (info.Type == llvm::InlineAsm::isLabel)
      continue;
    if (info.Type == llvm::InlineAsm::isClobber) {
      for (const std::string &codeText : info.Codes) {
        if (!validRegister(codeText)) {
          error(DiagnosticID::err_inline_asm, location,
                {"unknown target register in constraint '" + codeText + "'"});
          return false;
        }
      }
      continue;
    }
    bool isOutput = info.Type == llvm::InlineAsm::isOutput;
    clang::TargetInfo::ConstraintInfo clangInfo("", "");
    for (const std::string &codeText : info.Codes) {
      llvm::StringRef code(codeText);
      if (!validRegister(code)) {
        error(DiagnosticID::err_inline_asm, location,
              {"unknown target register in constraint '" + codeText + "'"});
        return false;
      }
      if (code.starts_with("{") || code.empty())
        continue;
      // Matching input operands are checked against the output list by
      // InlineAsm::verify; their target register is validated above.
      if (!isOutput) {
        bool matching = !code.empty();
        for (char character : code)
          matching &= character >= '0' && character <= '9';
        if (matching)
          continue;
      }
      std::string clangConstraint;
      if (isOutput) {
        clangConstraint = "=";
        if (info.isEarlyClobber)
          clangConstraint += "&";
      } else if (info.isIndirect) {
        clangConstraint += "*";
      }
      clangConstraint += codeText;
      clang::TargetInfo::ConstraintInfo candidate(clangConstraint, "");
      bool valid = isOutput
                       ? target->validateOutputConstraint(candidate)
                       : target->validateInputConstraint(outputs, candidate);
      if (!valid) {
        error(DiagnosticID::err_inline_asm, location,
              {"invalid target constraint '" + codeText + "'"});
        return false;
      }
      clangInfo = std::move(candidate);
    }
    if (isOutput)
      outputs.push_back(std::move(clangInfo));
  }
  return true;
}

bool Sema::Impl::validateInlineAsm(semir::TypeId functionType,
                                   llvm::StringRef constraints,
                                   TokenIndex location) {
  if (!validateInlineAsmTarget(constraints, location))
    return false;
  // Label constraints are lowered through blockaddress operands and are not
  // covered by InlineAsm::verify.
  if (constraints.contains("!"))
    return true;
  const semir::Type &record = Module.Types.get(functionType);
  if (record.Kind != semir::TypeKind::Function)
    return true;
  llvm::LLVMContext context;
  llvm::DenseMap<uint32_t, llvm::Type *> cache;
  llvm::DenseSet<uint32_t> active;
  std::string typeError;
  llvm::Type *result = getCDataLLVMType(semir::TypeId(record.Data0), context,
                                        cache, active, typeError);
  if (!result)
    return true;
  llvm::SmallVector<llvm::Type *, 8> parameters;
  for (semir::TypeId parameter :
       Module.Types.getTypeList(record.Data1, record.Data2)) {
    llvm::Type *type =
        getCDataLLVMType(parameter, context, cache, active, typeError);
    if (!type)
      return true;
    parameters.push_back(type);
  }
  auto *function =
      llvm::FunctionType::get(result, parameters, (record.Flags & 1) != 0);
  if (llvm::Error verifyError =
          llvm::InlineAsm::verify(function, constraints)) {
    error(DiagnosticID::err_inline_asm, location,
          {llvm::toString(std::move(verifyError))});
    return false;
  }
  return true;
}

llvm::Type *
Sema::Impl::getCDataLLVMType(semir::TypeId type, llvm::LLVMContext &context,
                             llvm::DenseMap<uint32_t, llvm::Type *> &cache,
                             llvm::DenseSet<uint32_t> &active,
                             std::string &error) {
  auto cached = cache.find(type.getRawEncoding());
  if (cached != cache.end())
    return cached->second;
  const semir::Type &record = Module.Types.get(type);
  llvm::Type *result = nullptr;
  switch (record.Kind) {
  case semir::TypeKind::Void:
    result = llvm::Type::getVoidTy(context);
    break;
  case semir::TypeKind::Integer:
    result = llvm::Type::getIntNTy(context, record.Data0);
    break;
  case semir::TypeKind::Float:
    switch (static_cast<semir::FloatKind>(record.Data0)) {
    case semir::FloatKind::Half:
      result = llvm::Type::getHalfTy(context);
      break;
    case semir::FloatKind::BFloat:
      result = llvm::Type::getBFloatTy(context);
      break;
    case semir::FloatKind::Float:
      result = llvm::Type::getFloatTy(context);
      break;
    case semir::FloatKind::Double:
      result = llvm::Type::getDoubleTy(context);
      break;
    case semir::FloatKind::X86_FP80:
      result = llvm::Type::getX86_FP80Ty(context);
      break;
    case semir::FloatKind::FP128:
      result = llvm::Type::getFP128Ty(context);
      break;
    case semir::FloatKind::PPC_FP128:
      result = llvm::Type::getPPC_FP128Ty(context);
      break;
    }
    break;
  case semir::TypeKind::Pointer:
    result = llvm::PointerType::get(context, record.Data1);
    break;
  case semir::TypeKind::Array: {
    llvm::Type *element = getCDataLLVMType(semir::TypeId(record.Data0), context,
                                           cache, active, error);
    if (!element)
      return nullptr;
    result = llvm::ArrayType::get(element, record.Data1);
    break;
  }
  case semir::TypeKind::Vector: {
    llvm::Type *element = getCDataLLVMType(semir::TypeId(record.Data0), context,
                                           cache, active, error);
    if (!element)
      return nullptr;
    if ((record.Flags & 1) != 0)
      result = llvm::ScalableVectorType::get(element, record.Data1);
    else
      result = llvm::FixedVectorType::get(element, record.Data1);
    break;
  }
  case semir::TypeKind::Struct: {
    if ((record.Flags & 2) != 0) {
      error = "C API types cannot be opaque";
      return nullptr;
    }
    if (!active.insert(type.getRawEncoding()).second) {
      error = "C API types cannot be recursive by value";
      return nullptr;
    }
    llvm::SmallVector<llvm::Type *, 8> fields;
    for (semir::TypeId field :
         Module.Types.getTypeList(record.Data0, record.Data1)) {
      llvm::Type *element =
          getCDataLLVMType(field, context, cache, active, error);
      if (!element) {
        active.erase(type.getRawEncoding());
        return nullptr;
      }
      fields.push_back(element);
    }
    result = llvm::StructType::get(context, fields, (record.Flags & 1) != 0);
    active.erase(type.getRawEncoding());
    break;
  }
  default:
    error = "type is not a C data type";
    return nullptr;
  }
  cache[type.getRawEncoding()] = result;
  return result;
}

void Sema::Impl::validateCApi() {
  if (CRecords.empty() && CEnums.empty() && CTypedefs.empty())
    return;

  std::string source = "typedef __INT8_TYPE__ int8_t;\n"
                       "typedef __UINT8_TYPE__ uint8_t;\n"
                       "typedef __INT16_TYPE__ int16_t;\n"
                       "typedef __UINT16_TYPE__ uint16_t;\n"
                       "typedef __INT32_TYPE__ int32_t;\n"
                       "typedef __UINT32_TYPE__ uint32_t;\n"
                       "typedef __INT64_TYPE__ int64_t;\n"
                       "typedef __UINT64_TYPE__ uint64_t;\n"
                       "typedef __INTPTR_TYPE__ intptr_t;\n"
                       "typedef __UINTPTR_TYPE__ uintptr_t;\n";
  for (semir::NameId include : Module.CIncludes)
    source += "#include " + Module.Names.get(include).str() + "\n";
  for (const std::string &declaration : Module.CDeclarations)
    source += declaration + "\n";

  std::string triple = Options.TargetTriple;
  if (triple.empty())
    triple = llvm::sys::getDefaultTargetTriple();
  llvm::SmallVector<const char *, 8> arguments;
  arguments.push_back("-x");
  arguments.push_back("c-header");
  arguments.push_back("-target");
  arguments.push_back(triple.c_str());
  arguments.push_back("-std=c11");
  std::string sourceDirectory = Options.SourceDirectory;
  if (!sourceDirectory.empty()) {
    arguments.push_back("-I");
    arguments.push_back(sourceDirectory.c_str());
  }

  CXIndex index = clang_createIndex(0, 0);
  CXUnsavedFile unsaved{"pllvm_c_api.h", source.c_str(), source.size()};
  CXTranslationUnit unit = clang_parseTranslationUnit(
      index, unsaved.Filename, arguments.data(),
      static_cast<int>(arguments.size()), &unsaved, 1, CXTranslationUnit_None);
  if (!unit) {
    clang_disposeIndex(index);
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot validate the C API declarations"});
    return;
  }

  llvm::StringMap<CXCursor> records;
  llvm::StringMap<CXCursor> unions;
  llvm::StringMap<CXCursor> enums;
  llvm::StringMap<CXCursor> typedefs;
  struct VisitorContext {
    llvm::StringMap<CXCursor> *Records;
    llvm::StringMap<CXCursor> *Unions;
    llvm::StringMap<CXCursor> *Enums;
    llvm::StringMap<CXCursor> *Typedefs;
  } visitorContext{&records, &unions, &enums, &typedefs};
  auto visitor = [](CXCursor cursor, CXCursor, CXClientData data) {
    VisitorContext &context = *static_cast<VisitorContext *>(data);
    llvm::StringMap<CXCursor> *target = nullptr;
    switch (clang_getCursorKind(cursor)) {
    case CXCursor_StructDecl:
      target = context.Records;
      break;
    case CXCursor_UnionDecl:
      target = context.Unions;
      break;
    case CXCursor_EnumDecl:
      target = context.Enums;
      break;
    case CXCursor_TypedefDecl:
      target = context.Typedefs;
      break;
    default:
      return CXChildVisit_Continue;
    }
    CXString spelling = clang_getCursorSpelling(cursor);
    std::string name = clang_getCString(spelling);
    clang_disposeString(spelling);
    if (!name.empty() && !target->count(name))
      (*target)[name] = cursor;
    return CXChildVisit_Continue;
  };
  clang_visitChildren(clang_getTranslationUnitCursor(unit), visitor,
                      &visitorContext);

  bool hadError = false;
  unsigned diagnosticCount = clang_getNumDiagnostics(unit);
  for (unsigned i = 0; i != diagnosticCount; ++i) {
    CXDiagnostic diagnostic = clang_getDiagnostic(unit, i);
    if (clang_getDiagnosticSeverity(diagnostic) >= CXDiagnostic_Error) {
      CXString message = clang_getDiagnosticSpelling(diagnostic);
      Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                         {std::string("C API declaration error: ") +
                          clang_getCString(message)});
      clang_disposeString(message);
      hadError = true;
    }
    clang_disposeDiagnostic(diagnostic);
  }
  if (hadError) {
    clang_disposeTranslationUnit(unit);
    clang_disposeIndex(index);
    return;
  }

  llvm::LLVMContext context;
  llvm::DataLayout dataLayout(Options.DataLayout);
  llvm::DenseMap<uint32_t, llvm::Type *> typeCache;
  llvm::DenseSet<uint32_t> activeTypes;

  auto layoutOf = [&](semir::TypeId type, uint64_t &size, uint64_t &align,
                      const llvm::StructLayout *&structLayout,
                      std::string &message) -> bool {
    message.clear();
    llvm::Type *llvmType =
        getCDataLLVMType(type, context, typeCache, activeTypes, message);
    if (!llvmType)
      return false;
    structLayout = nullptr;
    if (auto *record = llvm::dyn_cast<llvm::StructType>(llvmType)) {
      structLayout = dataLayout.getStructLayout(record);
      size = structLayout->getSizeInBytes();
      align = structLayout->getAlignment().value();
    } else {
      size = dataLayout.getTypeAllocSize(llvmType);
      align = dataLayout.getABITypeAlign(llvmType).value();
    }
    return true;
  };

  auto targetType = [&](llvm::StringRef name) -> semir::TypeId {
    auto found = NamedTypes.find(name);
    return found == NamedTypes.end() ? semir::TypeId() : found->second;
  };

  for (const CRecordInfo &info : CRecords) {
    llvm::StringMap<CXCursor> &table = info.Union ? unions : records;
    auto found = table.find(info.Name);
    if (found == table.end()) {
      error(DiagnosticID::err_c_abi, info.Node,
            {"cannot find C declaration for '" + info.Name + "'"});
      continue;
    }
    semir::TypeId type = targetType(info.Target);
    if (!type.isValid()) {
      error(DiagnosticID::err_c_abi, info.Node,
            {"unknown pllvm type for C declaration '" + info.Name + "'"});
      continue;
    }
    uint64_t size = 0;
    uint64_t align = 0;
    const llvm::StructLayout *structLayout = nullptr;
    std::string message;
    if (!layoutOf(type, size, align, structLayout, message)) {
      error(DiagnosticID::err_c_abi, info.Node,
            {std::string("cannot validate C declaration '") + info.Name +
             "': " + message});
      continue;
    }
    CXType ctype = clang_getCursorType(found->second);
    long long csize = clang_Type_getSizeOf(ctype);
    long long calign = clang_Type_getAlignOf(ctype);
    if (csize < 0 || calign < 0) {
      error(DiagnosticID::err_c_abi, info.Node,
            {"cannot determine the C layout of '" + info.Name + "'"});
      continue;
    }
    if (static_cast<uint64_t>(csize) != size ||
        static_cast<uint64_t>(calign) != align) {
      error(DiagnosticID::err_c_abi, info.Node,
            {std::string("C declaration '") + info.Name + "' has size " +
             llvm::Twine(csize).str() + " and alignment " +
             llvm::Twine(calign).str() + ", but the pllvm type has size " +
             llvm::Twine(size).str() + " and alignment " +
             llvm::Twine(align).str()});
      continue;
    }

    struct FieldContext {
      bool HasBitField = false;
      unsigned Count = 0;
      llvm::SmallVector<long long, 0> Offsets{};
      llvm::SmallVector<int, 0> Widths{};
      std::string Error;
    } fieldContext;
    auto fieldVisitor = [](CXCursor field, CXClientData data) {
      FieldContext &context = *static_cast<FieldContext *>(data);
      ++context.Count;
      context.Offsets.push_back(clang_Cursor_getOffsetOfField(field));
      if (clang_Cursor_isBitField(field)) {
        context.HasBitField = true;
        int width = clang_getFieldDeclBitWidth(field);
        context.Widths.push_back(width);
        long long fieldSize = clang_Type_getSizeOf(clang_getCursorType(field));
        if (width <= 0 || fieldSize < 0 ||
            static_cast<unsigned long long>(width) >
                static_cast<unsigned long long>(fieldSize) * 8) {
          CXString spelling = clang_getCursorSpelling(field);
          context.Error = "invalid bitfield width for C field '" +
                          std::string(clang_getCString(spelling)) + "'";
          clang_disposeString(spelling);
          return CXVisit_Break;
        }
      }
      return CXVisit_Continue;
    };
    clang_Type_visitFields(ctype, fieldVisitor, &fieldContext);
    if (!fieldContext.Error.empty()) {
      error(DiagnosticID::err_c_abi, info.Node, {fieldContext.Error});
      continue;
    }
    if (info.Union || fieldContext.HasBitField)
      continue;
    if (fieldContext.Count != info.Fields.size()) {
      error(DiagnosticID::err_c_abi, info.Node,
            {std::string("C declaration '") + info.Name + "' has " +
             llvm::Twine(fieldContext.Count).str() + " fields, but " +
             llvm::Twine(info.Fields.size()).str() + " were declared"});
      continue;
    }
    if (structLayout) {
      bool mismatch = false;
      for (size_t i = 0; i != info.Fields.size(); ++i) {
        uint64_t expected = structLayout->getElementOffset(i) * 8;
        if (fieldContext.Offsets[i] < 0 ||
            static_cast<uint64_t>(fieldContext.Offsets[i]) != expected) {
          mismatch = true;
          break;
        }
      }
      if (mismatch) {
        error(DiagnosticID::err_c_abi, info.Node,
              {std::string("C declaration '") + info.Name +
               "' field offsets do not match the pllvm type"});
      }
    }
  }

  for (const CEnumInfo &info : CEnums) {
    auto found = enums.find(info.Name);
    if (found == enums.end()) {
      error(DiagnosticID::err_c_abi, info.Node,
            {"cannot find C enum declaration for '" + info.Name + "'"});
      continue;
    }
    semir::TypeId type = targetType(info.Target);
    uint64_t size = 0;
    uint64_t align = 0;
    const llvm::StructLayout *structLayout = nullptr;
    std::string message;
    if (!type.isValid() ||
        !layoutOf(type, size, align, structLayout, message)) {
      error(DiagnosticID::err_c_abi, info.Node,
            {"cannot validate C enum '" + info.Name + "'"});
      continue;
    }
    CXType ctype = clang_getCursorType(found->second);
    long long csize = clang_Type_getSizeOf(ctype);
    long long calign = clang_Type_getAlignOf(ctype);
    if (csize < 0 || calign < 0 || static_cast<uint64_t>(csize) != size ||
        static_cast<uint64_t>(calign) != align) {
      error(DiagnosticID::err_c_abi, info.Node,
            {std::string("C enum '") + info.Name +
             "' layout does not match the pllvm type"});
      continue;
    }
    unsigned count = 0;
    struct EnumContext {
      unsigned *Count;
      bool Mismatch = false;
      llvm::ArrayRef<CEnumMember> Members;
    } enumContext{&count, false, info.Members};
    auto enumVisitor = [](CXCursor cursor, CXCursor, CXClientData data) {
      EnumContext &context = *static_cast<EnumContext *>(data);
      if (clang_getCursorKind(cursor) != CXCursor_EnumConstantDecl)
        return CXChildVisit_Continue;
      if (*context.Count >= context.Members.size()) {
        context.Mismatch = true;
        return CXChildVisit_Break;
      }
      const CEnumMember &member = context.Members[*context.Count];
      if (member.Value &&
          clang_getEnumConstantDeclValue(cursor) != *member.Value)
        context.Mismatch = true;
      ++*context.Count;
      return CXChildVisit_Continue;
    };
    clang_visitChildren(found->second, enumVisitor, &enumContext);
    if (enumContext.Mismatch || count != info.Members.size())
      error(DiagnosticID::err_c_abi, info.Node,
            {std::string("C enum '") + info.Name +
             "' values do not match the annotation"});
  }

  for (const CTypedefInfo &info : CTypedefs) {
    auto found = typedefs.find(info.Name);
    if (found == typedefs.end()) {
      error(DiagnosticID::err_c_abi, info.Node,
            {"cannot find C typedef '" + info.Name + "'"});
      continue;
    }
    semir::TypeId type = targetType(info.Target);
    uint64_t size = 0;
    uint64_t align = 0;
    const llvm::StructLayout *structLayout = nullptr;
    std::string message;
    if (!type.isValid() ||
        !layoutOf(type, size, align, structLayout, message)) {
      error(DiagnosticID::err_c_abi, info.Node,
            {"cannot validate C typedef '" + info.Name + "'"});
      continue;
    }
    CXType ctype = clang_getCursorType(found->second);
    long long csize = clang_Type_getSizeOf(ctype);
    long long calign = clang_Type_getAlignOf(ctype);
    if (csize < 0 || calign < 0 || static_cast<uint64_t>(csize) != size ||
        static_cast<uint64_t>(calign) != align) {
      error(DiagnosticID::err_c_abi, info.Node,
            {std::string("C typedef '") + info.Name +
             "' layout does not match the pllvm type"});
    }
  }

  clang_disposeTranslationUnit(unit);
  clang_disposeIndex(index);
}

void Sema::Impl::prepareGlobals() {
  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) != NodeKind::Global)
      continue;
    if (!isEnabled(item))
      continue;
    Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(item),
                  Parsed.Tree.getEndTokenIndex(item));
    std::string name = stripSigil(cursor.spelling());
    if (name.empty() || GlobalNames.count(name))
      continue;
    if (ImportedSymbols.contains(name)) {
      error(DiagnosticID::err_duplicate_definition, item, {name});
      continue;
    }
    cursor.advance();
    cursor.consume(TokenKind::Equal);
    semir::Linkage linkage = semir::Linkage::External;
    semir::Visibility visibility = semir::Visibility::Default;
    bool dsoLocal = false;
    parseLinkageAndVisibility(cursor, linkage, visibility, dsoLocal);
    while (!cursor.atEnd() && !cursor.atKeyword("global") &&
           !cursor.atKeyword("constant") && !cursor.atKeyword("external"))
      cursor.advance();
    if (cursor.atKeyword("external"))
      cursor.advance();
    cursor.consumeKeyword("global");
    cursor.consumeKeyword("constant");
    semir::TypeId type = parseType(cursor);
    semir::Global placeholder;
    placeholder.Name = Module.Names.add(name);
    placeholder.Type = type;
    placeholder.Init =
        Module.Constants.addSimple(semir::ConstantKind::Zero, type);
    placeholder.IsDeclaration = true;
    semir::GlobalId id(static_cast<uint32_t>(Module.Globals.size()));
    Module.Globals.push_back(placeholder);
    GlobalNames[name] = id;
  }
  // Pre-register global names and types so initializers can refer forward.
  for (NodeId item : Parsed.Items) {
    NodeKind kind = Parsed.Tree.getNodeKind(item);
    if (!isEnabled(item))
      continue;
    if (kind == NodeKind::Alias || kind == NodeKind::IFunc)
      continue;
    if (kind == NodeKind::Global || kind == NodeKind::Comdat) {
      if (kind == NodeKind::Comdat) {
        Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(item),
                      Parsed.Tree.getEndTokenIndex(item));
        std::string name = stripSigil(cursor.spelling());
        cursor.advance();
        cursor.consume(TokenKind::Equal);
        std::string comdatKind;
        if (cursor.atKeyword("comdat")) {
          cursor.advance();
          comdatKind = cursor.spelling().str();
        }
        semir::Comdat comdat;
        comdat.Name = Module.Names.add(name);
        comdat.Kind = Module.Names.add(comdatKind);
        semir::ComdatId id(static_cast<uint32_t>(Module.Comdats.size()));
        Module.Comdats.push_back(comdat);
        Comdats[name] = id;
        continue;
      }
      parseGlobal(item);
      GlobalNodes.push_back(item);
    }
  }
  for (NodeId item : Parsed.Items) {
    NodeKind kind = Parsed.Tree.getNodeKind(item);
    if (!isEnabled(item))
      continue;
    if (kind == NodeKind::Alias || kind == NodeKind::IFunc)
      parseGlobal(item);
  }
}

void Sema::Impl::parseGlobal(NodeId node) {
  Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(node),
                Parsed.Tree.getEndTokenIndex(node));
  semir::NameId nameId;
  std::string name = stripSigil(cursor.spelling());
  TokenIndex nameIndex = cursor.getIndex();
  if (llvm::StringRef(name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, nameIndex, {name});
  if (llvm::StringRef(name).starts_with("llvm.")) {
    llvm::Intrinsic::ID intrinsic = llvm::Intrinsic::lookupIntrinsicID(name);
    if (intrinsic == llvm::Intrinsic::not_intrinsic) {
      error(DiagnosticID::err_invalid_intrinsic, nameIndex, {name});
    } else {
      llvm::StringRef triple = Options.TargetTriple;
      auto checkTarget = [&](llvm::StringRef prefix, llvm::StringRef arch) {
        if (llvm::StringRef(name).starts_with(prefix) &&
            !triple.starts_with(arch))
          error(DiagnosticID::err_invalid_intrinsic, nameIndex,
                {name + " is not available for target " + triple.str()});
      };
      checkTarget("llvm.x86.", "x86_64");
      checkTarget("llvm.aarch64.", "aarch64");
      checkTarget("llvm.riscv.", "riscv");
    }
  }
  if (FunctionNames.count(name)) {
    error(DiagnosticID::err_duplicate_definition, nameIndex, {name});
    return;
  }
  nameId = Module.Names.add(name);
  cursor.advance();
  if (!expect(cursor, TokenKind::Equal, "="))
    return;

  semir::Linkage linkage = semir::Linkage::External;
  semir::Visibility visibility = semir::Visibility::Default;
  bool dsoLocal = false;
  parseLinkageAndVisibility(cursor, linkage, visibility, dsoLocal);

  if (cursor.atKeyword("alias") || cursor.atKeyword("ifunc")) {
    if (GlobalNames.count(name) || AliasNames.contains(name)) {
      error(DiagnosticID::err_duplicate_definition, nameIndex, {name});
      return;
    }
    AliasNames.insert(name);
    bool isIFunc = cursor.atKeyword("ifunc");
    cursor.advance();
    semir::TypeId type = parseType(cursor);
    cursor.consume(TokenKind::Comma);
    semir::TypeId aliaseeType = parseType(cursor);
    semir::ValueId aliasee = parseValue(aliaseeType, cursor);
    semir::Alias alias;
    alias.Name = nameId;
    alias.Type = type;
    alias.Aliasee = aliasee;
    alias.Link = linkage;
    alias.Vis = visibility;
    semir::AliasId aliasId(static_cast<uint32_t>(Module.Aliases.size()));
    Module.Aliases.push_back(alias);
    if (isIFunc) {
      // ifuncs have the same surface form; codegen treats them as aliases.
    }
    (void)aliasId;
    return;
  }

  while (cursor.atKeyword("thread_local")) {
    cursor.advance();
    if (cursor.at(TokenKind::LParen)) {
      unsigned depth = 0;
      do {
        if (cursor.at(TokenKind::LParen))
          ++depth;
        else if (cursor.at(TokenKind::RParen))
          --depth;
        cursor.advance();
      } while (!cursor.atEnd() && depth != 0);
    }
  }
  while (cursor.atKeyword("unnamed_addr") ||
         cursor.atKeyword("local_unnamed_addr"))
    cursor.advance();

  if (cursor.atKeyword("addrspace")) {
    cursor.advance();
    expect(cursor, TokenKind::LParen, "(");
    cursor.advance();
    expect(cursor, TokenKind::RParen, ")");
  }
  if (cursor.atKeyword("extern_weak"))
    cursor.advance();

  bool isConstant = false;
  bool isDeclaration = false;
  if (cursor.atKeyword("global")) {
    cursor.advance();
  } else if (cursor.atKeyword("constant")) {
    isConstant = true;
    cursor.advance();
  } else if (cursor.atKeyword("external")) {
    isDeclaration = true;
    cursor.advance();
    cursor.consumeKeyword("global");
    cursor.consumeKeyword("constant");
  } else {
    error(DiagnosticID::err_expected_token, cursor.getIndex(),
          {"global", cursor.spelling().str()});
    return;
  }

  semir::TypeId type = parseType(cursor);
  semir::ConstantId init =
      Module.Constants.addSimple(semir::ConstantKind::Zero, type);
  if (!isDeclaration && !cursor.atEnd() && !cursor.at(TokenKind::Comma))
    init = parseConstant(type, cursor);

  semir::Global global;
  global.Name = nameId;
  global.Type = type;
  global.Init = init;
  global.Link = linkage;
  global.Vis = visibility;
  global.IsConstant = isConstant;
  global.IsDeclaration = isDeclaration;

  while (!cursor.atEnd()) {
    if (cursor.at(TokenKind::AttrGroup) || cursor.at(TokenKind::String) ||
        (cursor.at(TokenKind::Identifier) &&
         isAttributeKeyword(cursor.spelling()))) {
      llvm::SmallVector<semir::AttributeId, 0> attributes;
      parseAttributes(cursor, attributes, false);
      global.Attributes.append(attributes.begin(), attributes.end());
      continue;
    }
    if (cursor.consume(TokenKind::Comma)) {
      if (cursor.atKeyword("align")) {
        cursor.advance();
        uint64_t alignment = 0;
        if (!cursor.spelling().getAsInteger(10, alignment))
          global.Alignment = static_cast<uint32_t>(alignment);
        cursor.advance();
      } else if (cursor.atKeyword("section")) {
        cursor.advance();
        global.Section = Module.Names.add(parseString(cursor));
      } else if (cursor.atKeyword("comdat")) {
        cursor.advance();
        if (cursor.at(TokenKind::LParen)) {
          cursor.advance();
          std::string comdatName = stripSigil(cursor.spelling());
          cursor.advance();
          cursor.consume(TokenKind::RParen);
          global.Comdat = Module.Names.add(comdatName);
        } else {
          global.Comdat = Module.Names.add(stripSigil(cursor.spelling()));
          cursor.advance();
        }
      } else {
        cursor.advance();
      }
    } else {
      break;
    }
  }

  if (hasAttribute(node, "c_global")) {
    std::string cname = getAttributeString(node, "c_global");
    if (cname.empty() || cname == "c_global")
      cname = name;
    if (linkage == semir::Linkage::Internal ||
        linkage == semir::Linkage::Private) {
      error(DiagnosticID::err_c_abi, node,
            {"#[c_global] requires external linkage"});
    } else if (isDeclaration) {
      error(DiagnosticID::err_c_abi, node,
            {"#[c_global] requires a global definition"});
    } else if (!isValidCName(cname)) {
      error(DiagnosticID::err_c_abi, node,
            {"invalid C global name '" + cname + "'"});
    } else if (CLinkNames.count(cname)) {
      error(DiagnosticID::err_c_abi, node,
            {"C name '" + cname + "' is already used by " + CLinkNames[cname]});
    } else if (auto clash = CIdentifierNames.find(cname);
               clash != CIdentifierNames.end()) {
      error(DiagnosticID::err_c_abi, node,
            {"C name '" + cname + "' is already used by " + clash->second});
    } else {
      auto self = GlobalNames.find(name);
      auto occupying = GlobalNames.find(cname);
      if (FunctionNames.count(cname) ||
          (occupying != GlobalNames.end() &&
           (self == GlobalNames.end() || occupying->second != self->second))) {
        error(DiagnosticID::err_c_abi, node,
              {"C name '" + cname + "' conflicts with an existing symbol"});
      } else {
        CLinkNames[cname] = "another exported symbol";
        global.HasCExport = true;
        if (cname != name) {
          global.Name = Module.Names.add(cname);
          global.CExportName = global.Name;
        }
      }
    }
  }
  if (AliasNames.contains(name)) {
    error(DiagnosticID::err_duplicate_definition, nameIndex, {name});
    return;
  }
  auto existing = GlobalNames.find(name);
  if (existing != GlobalNames.end()) {
    semir::Global &stored = Module.Globals[existing->second.getRawEncoding()];
    if (!stored.IsDeclaration) {
      error(DiagnosticID::err_duplicate_definition, nameIndex, {name});
      return;
    }
    stored = global;
    return;
  }
  semir::GlobalId id(static_cast<uint32_t>(Module.Globals.size()));
  Module.Globals.push_back(global);
  GlobalNames[name] = id;
}

void Sema::Impl::parseTypeBody(NodeId node) {
  Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(node),
                Parsed.Tree.getEndTokenIndex(node));
  std::string name = stripSigil(cursor.spelling());
  cursor.advance();
  cursor.consume(TokenKind::Equal);
  if (!cursor.consumeKeyword("type")) {
    error(DiagnosticID::err_expected_token, cursor.getIndex(),
          {"type", cursor.spelling().str()});
    return;
  }
  auto it = NamedTypes.find(name);
  if (it == NamedTypes.end())
    return;
  semir::TypeId typeId = it->second;
  if (cursor.atKeyword("opaque")) {
    Module.Types.setStructOpaque(typeId, true);
    return;
  }

  bool packed = false;
  llvm::SmallVector<semir::TypeId, 0> fields;
  if (cursor.at(TokenKind::LBrace)) {
    cursor.advance();
    while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
      fields.push_back(parseType(cursor));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    expect(cursor, TokenKind::RBrace, "}");
  } else if (cursor.at(TokenKind::Less) &&
             cursor.peek(1).Kind == TokenKind::LBrace) {
    packed = true;
    cursor.advance(2);
    while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
      fields.push_back(parseType(cursor));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    expect(cursor, TokenKind::RBrace, "}");
    expect(cursor, TokenKind::Greater, ">");
  } else {
    // A type alias to an existing type.
    semir::TypeId alias = parseType(cursor);
    // Named aliases are represented by copying the resolved type record.
    Module.Types.setStructBody(typeId, {alias}, false);
    return;
  }
  Module.Types.setStructBody(typeId, fields, packed);
}

std::optional<semir::ConstantId>
Sema::Impl::getConstValue(llvm::StringRef name) const {
  auto binding = ConstBindings.find(name);
  if (binding != ConstBindings.end())
    return binding->second;
  auto it = ConstValues.find(name);
  if (it == ConstValues.end())
    return std::nullopt;
  return it->second.Value;
}

void Sema::Impl::prepareConstants() {
  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) != NodeKind::MetaConst)
      continue;
    if (!isEnabled(item))
      continue;
    parseConst(item);
  }
}

semir::TypeId
Sema::Impl::importType(const semir::Module &source, semir::TypeId type,
                       llvm::DenseMap<uint32_t, semir::TypeId> &cache) {
  auto cached = cache.find(type.getRawEncoding());
  if (cached != cache.end())
    return cached->second;
  const semir::Type &record = source.Types.get(type);
  semir::TypeId result;
  switch (record.Kind) {
  case semir::TypeKind::Void:
    result = Module.VoidType;
    break;
  case semir::TypeKind::Integer:
    result = Module.Types.addInteger(record.Data0);
    break;
  case semir::TypeKind::Float:
    result = Module.Types.addFloat(static_cast<semir::FloatKind>(record.Data0));
    break;
  case semir::TypeKind::Pointer:
    // Opaque pointers only need the address space; preserving the pointee is
    // unnecessary for semantic identity.
    result = Module.Types.addPointer(Module.VoidType, record.Data1);
    break;
  case semir::TypeKind::Array:
    result = Module.Types.addArray(
        importType(source, semir::TypeId(record.Data0), cache), record.Data1);
    break;
  case semir::TypeKind::Vector:
    result = Module.Types.addVector(
        importType(source, semir::TypeId(record.Data0), cache), record.Data1,
        (record.Flags & 1) != 0);
    break;
  case semir::TypeKind::Struct: {
    llvm::StringRef name = source.Names.get(semir::NameId(record.Data2));
    if (!name.empty()) {
      auto existing = NamedTypes.find(name);
      if (existing != NamedTypes.end()) {
        result = existing->second;
        break;
      }
      result = Module.Types.addNamedStruct(Module.Names.add(name));
      cache[type.getRawEncoding()] = result;
      llvm::SmallVector<semir::TypeId, 0> fields;
      for (semir::TypeId field :
           source.Types.getTypeList(record.Data0, record.Data1))
        fields.push_back(importType(source, field, cache));
      Module.Types.setStructBody(result, fields, (record.Flags & 1) != 0);
      Module.Types.setStructOpaque(result, (record.Flags & 2) != 0);
      return result;
    }
    llvm::SmallVector<semir::TypeId, 0> fields;
    for (semir::TypeId field :
         source.Types.getTypeList(record.Data0, record.Data1))
      fields.push_back(importType(source, field, cache));
    result = Module.Types.addStruct(fields, (record.Flags & 1) != 0,
                                    semir::NameId());
    break;
  }
  case semir::TypeKind::Function: {
    llvm::SmallVector<semir::TypeId, 0> params;
    for (semir::TypeId param :
         source.Types.getTypeList(record.Data1, record.Data2))
      params.push_back(importType(source, param, cache));
    result = Module.Types.addFunction(
        importType(source, semir::TypeId(record.Data0), cache), params,
        (record.Flags & 1) != 0);
    break;
  }
  case semir::TypeKind::Label:
    result = Module.LabelType;
    break;
  case semir::TypeKind::Token:
    result = Module.TokenType;
    break;
  case semir::TypeKind::Metadata:
    result = Module.MetadataType;
    break;
  case semir::TypeKind::TargetExt:
    result = Module.Types.add(record);
    break;
  }
  cache[type.getRawEncoding()] = result;
  return result;
}

void Sema::Impl::importDeclarations() {
  llvm::StringMap<std::pair<semir::FunctionId, std::string>> importedFunctions;
  llvm::StringMap<std::pair<semir::GlobalId, std::string>> importedGlobals;
  for (const ImportedModule &import : Options.ImportedModules) {
    if (!import.Module)
      continue;
    bool isLibcPackage =
        llvm::StringRef(import.Path).starts_with("pllvm.libc.");
    llvm::DenseMap<uint32_t, semir::TypeId> typeCache;
    const semir::Module &source = *import.Module;
    auto importAttribute = [&](semir::AttributeId id) {
      const semir::Attribute &attribute = source.Attributes.get(id);
      semir::Attribute copy;
      copy.Kind = attribute.Kind;
      copy.Name = Module.Names.add(source.Names.get(attribute.Name));
      copy.Value = attribute.Value;
      if (attribute.Type.isValid())
        copy.Type = importType(source, attribute.Type, typeCache);
      return Module.Attributes.add(copy);
    };
    llvm::StringSet<> selectedNames;
    auto reportCollision = [&](llvm::StringRef name) {
      Diagnostics.report(DiagnosticID::err_import_collision, import.Location,
                         {name.str()});
    };
    auto registerFunction = [&](llvm::StringRef sourceName,
                                llvm::StringRef localName,
                                semir::FunctionId id) {
      auto add = [&](llvm::StringRef key) {
        if (key.empty())
          return;
        auto existing = FunctionNames.find(key);
        if (existing != FunctionNames.end()) {
          if (existing->second != id)
            reportCollision(key);
          return;
        }
        FunctionNames.try_emplace(key, id);
        ImportedSymbols.insert(key);
      };
      add(localName);
      if (!import.Path.empty())
        add(import.Path + "." + sourceName.str());
      if (!import.Alias.empty())
        add(import.Alias + "." + sourceName.str());
    };
    auto registerGlobal = [&](llvm::StringRef sourceName,
                              llvm::StringRef localName, semir::GlobalId id) {
      auto add = [&](llvm::StringRef key) {
        if (key.empty())
          return;
        auto existing = GlobalNames.find(key);
        if (existing != GlobalNames.end()) {
          if (existing->second != id)
            reportCollision(key);
          return;
        }
        GlobalNames.try_emplace(key, id);
        ImportedSymbols.insert(key);
      };
      add(localName);
      if (!import.Path.empty())
        add(import.Path + "." + sourceName.str());
      if (!import.Alias.empty())
        add(import.Alias + "." + sourceName.str());
    };
    for (const semir::Function &function : source.Functions) {
      if (function.IsDeclaration && !isLibcPackage)
        continue;
      if (function.Link == semir::Linkage::Internal ||
          function.Link == semir::Linkage::Private)
        continue;
      llvm::StringRef name = source.Names.get(function.Name);
      if (name.empty())
        continue;
      llvm::StringRef localName = name;
      if (!import.Selected.empty()) {
        localName = {};
        for (const auto &selected : import.Selected)
          if (selected.first == name) {
            localName = selected.second.empty() ? name : selected.second;
            selectedNames.insert(name);
          }
        if (localName.empty())
          continue;
      }
      semir::FunctionId id;
      auto existing = importedFunctions.find(name);
      if (existing != importedFunctions.end()) {
        if (existing->second.second != import.Path) {
          reportCollision(name);
          continue;
        }
        id = existing->second.first;
      } else {
        semir::Function declaration;
        declaration.Name = Module.Names.add(name);
        declaration.Type = importType(source, function.Type, typeCache);
        const semir::Type &importedType = Module.Types.get(declaration.Type);
        llvm::ArrayRef<semir::TypeId> importedParams =
            Module.Types.getTypeList(importedType.Data1, importedType.Data2);
        for (size_t param = 0; param != importedParams.size(); ++param) {
          semir::ValueId value = Module.Values.add(
              semir::ValueKind::Argument, importedParams[param],
              static_cast<uint32_t>(param));
          declaration.Params.push_back(value);
          declaration.ParamNames.push_back(Module.Names.add(
              param < function.ParamNames.size()
                  ? source.Names.get(function.ParamNames[param])
                  : llvm::StringRef()));
        }
        declaration.Link = semir::Linkage::External;
        declaration.IsDeclaration = true;
        declaration.IsExternal = function.IsDeclaration;
        if (function.TargetCpu.isValid())
          declaration.TargetCpu =
              Module.Names.add(source.Names.get(function.TargetCpu));
        if (function.TargetFeatures.isValid())
          declaration.TargetFeatures =
              Module.Names.add(source.Names.get(function.TargetFeatures));
        if (function.TuneCpu.isValid())
          declaration.TuneCpu =
              Module.Names.add(source.Names.get(function.TuneCpu));
        for (semir::AttributeId attribute : function.Attributes)
          declaration.Attributes.push_back(importAttribute(attribute));
        for (semir::AttributeId attribute : function.ReturnAttributes)
          declaration.ReturnAttributes.push_back(importAttribute(attribute));
        declaration.ParamAttributes.resize(function.ParamAttributes.size());
        for (size_t param = 0; param != function.ParamAttributes.size();
             ++param)
          for (semir::AttributeId attribute : function.ParamAttributes[param])
            declaration.ParamAttributes[param].push_back(
                importAttribute(attribute));
        id = semir::FunctionId(static_cast<uint32_t>(Module.Functions.size()));
        Module.Functions.push_back(declaration);
        importedFunctions[name] = {id, import.Path};
      }
      registerFunction(name, localName, id);
    }
    for (const semir::Global &global : source.Globals) {
      if (global.IsDeclaration && !isLibcPackage)
        continue;
      if (global.Link == semir::Linkage::Internal ||
          global.Link == semir::Linkage::Private)
        continue;
      llvm::StringRef name = source.Names.get(global.Name);
      if (name.empty())
        continue;
      llvm::StringRef localName = name;
      if (!import.Selected.empty()) {
        localName = {};
        for (const auto &selected : import.Selected)
          if (selected.first == name) {
            localName = selected.second.empty() ? name : selected.second;
            selectedNames.insert(name);
          }
        if (localName.empty())
          continue;
      }
      semir::GlobalId id;
      auto existing = importedGlobals.find(name);
      if (existing != importedGlobals.end()) {
        if (existing->second.second != import.Path) {
          reportCollision(name);
          continue;
        }
        id = existing->second.first;
      } else {
        semir::Global declaration;
        declaration.Name = Module.Names.add(name);
        declaration.Type = importType(source, global.Type, typeCache);
        declaration.Link = semir::Linkage::External;
        declaration.IsDeclaration = true;
        id = semir::GlobalId(static_cast<uint32_t>(Module.Globals.size()));
        Module.Globals.push_back(declaration);
        importedGlobals[name] = {id, import.Path};
      }
      registerGlobal(name, localName, id);
    }
    for (const auto &selected : import.Selected) {
      if (selectedNames.contains(selected.first))
        continue;
      bool isMeta = false;
      if (import.Meta) {
        isMeta = import.Meta->MetaFunctions.contains(selected.first) ||
                 import.Meta->ProcMacros.contains(selected.first);
      }
      if (!isMeta)
        Diagnostics.report(DiagnosticID::err_import_name_not_found,
                           import.Location, {import.Path, selected.first});
    }
  }
}

void Sema::Impl::importCHeaders() {
  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) != NodeKind::MetaImportC)
      continue;
    if (!isEnabled(item))
      continue;
    Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(item),
                  Parsed.Tree.getEndTokenIndex(item));
    if (!cursor.consumeKeyword("importC"))
      continue;
    llvm::SmallVector<std::string, 0> headers;
    if (cursor.at(TokenKind::LBracket)) {
      cursor.advance();
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
        if (cursor.at(TokenKind::String)) {
          headers.push_back(unquote(cursor.spelling()));
          cursor.advance();
        }
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(TokenKind::RBracket);
    } else if (cursor.at(TokenKind::String)) {
      headers.push_back(unquote(cursor.spelling()));
      cursor.advance();
    } else {
      error(DiagnosticID::err_expected_token, cursor.getIndex(),
            {"header string", cursor.spelling().str()});
      continue;
    }
    std::string nameSpace;
    if (cursor.consumeKeyword("as") && cursor.at(TokenKind::Identifier)) {
      nameSpace = cursor.spelling().str();
      cursor.advance();
    }
    if (nameSpace.empty()) {
      error(DiagnosticID::err_c_abi, cursor.getIndex(),
            {"importC requires an 'as' namespace"});
      continue;
    }
    for (const std::string &header : headers)
      importCHeader(header, nameSpace);
  }
}

semir::TypeId Sema::Impl::convertCType(CXType type) {
  type = clang_getCanonicalType(type);
  switch (type.kind) {
  case CXType_Void:
    return Module.VoidType;
  case CXType_Bool:
    return Module.Types.addInteger(1);
  case CXType_Char_S:
  case CXType_Char_U:
  case CXType_SChar:
  case CXType_UChar:
    return Module.Types.addInteger(8);
  case CXType_Short:
  case CXType_UShort:
  case CXType_Char16:
    return Module.Types.addInteger(16);
  case CXType_Int:
  case CXType_UInt:
  case CXType_Char32:
    return Module.Types.addInteger(32);
  case CXType_Long:
  case CXType_ULong:
  case CXType_LongLong:
  case CXType_ULongLong:
  case CXType_Int128:
  case CXType_UInt128: {
    long long size = clang_Type_getSizeOf(type);
    return Module.Types.addInteger(size > 0 ? static_cast<unsigned>(size * 8)
                                            : 64);
  }
  case CXType_Float:
    return Module.Types.addFloat(semir::FloatKind::Float);
  case CXType_Double:
    return Module.Types.addFloat(semir::FloatKind::Double);
  case CXType_LongDouble:
    return Module.Types.addFloat(semir::FloatKind::X86_FP80);
  case CXType_Pointer:
  case CXType_BlockPointer:
  case CXType_MemberPointer:
    return Module.Types.addPointer(Module.VoidType, 0);
  case CXType_Enum:
    return Module.Types.addInteger(32);
  case CXType_Elaborated:
    return convertCType(clang_Type_getNamedType(type));
  case CXType_Attributed:
    return convertCType(clang_Type_getModifiedType(type));
  case CXType_ConstantArray: {
    CXType element = clang_getArrayElementType(type);
    long long count = clang_getArraySize(type);
    return count > 0 ? Module.Types.addArray(convertCType(element),
                                             static_cast<uint64_t>(count))
                     : Module.Types.addPointer(Module.VoidType, 0);
  }
  case CXType_IncompleteArray:
  case CXType_VariableArray:
    return Module.Types.addPointer(Module.VoidType, 0);
  case CXType_Vector: {
    CXType element = clang_getElementType(type);
    long long count = clang_getNumElements(type);
    return count > 0
               ? Module.Types.addVector(convertCType(element),
                                        static_cast<uint64_t>(count), false)
               : Module.Types.addInteger(32);
  }
  case CXType_FunctionProto: {
    semir::TypeId result = convertCType(clang_getResultType(type));
    llvm::SmallVector<semir::TypeId, 0> parameters;
    int argumentCount = clang_getNumArgTypes(type);
    for (int i = 0; i < argumentCount; ++i)
      parameters.push_back(convertCType(clang_getArgType(type, i)));
    return Module.Types.addFunction(result, parameters,
                                    clang_isFunctionTypeVariadic(type) != 0);
  }
  case CXType_Record: {
    CXCursor declaration = clang_getTypeDeclaration(type);
    CXString spelling = clang_getTypeSpelling(type);
    std::string name = clang_getCString(spelling);
    clang_disposeString(spelling);
    if (name.empty())
      name = "anonymous";
    std::string key = CRecordNamespace + ":" + name;
    auto existing = CRecordTypes.find(key);
    if (existing != CRecordTypes.end())
      return existing->second;
    long long size = clang_Type_getSizeOf(type);
    bool isUnion = clang_getCursorKind(declaration) == CXCursor_UnionDecl;
    bool hasBitField = false;
    llvm::SmallVector<semir::TypeId, 0> fields;
    struct FieldContext {
      Sema::Impl *Self;
      llvm::SmallVector<semir::TypeId, 0> *Fields;
      bool *HasBitField;
    } fieldContext{this, &fields, &hasBitField};
    auto fieldVisitor = [](CXCursor cursor, CXClientData data) {
      FieldContext &context = *static_cast<FieldContext *>(data);
      if (clang_Cursor_isBitField(cursor))
        *context.HasBitField = true;
      semir::TypeId field =
          context.Self->convertCType(clang_getCursorType(cursor));
      context.Fields->push_back(field);
      return CXVisit_Continue;
    };
    clang_Type_visitFields(type, fieldVisitor, &fieldContext);
    if (isUnion || hasBitField || fields.empty() || size <= 0) {
      semir::TypeId byte = Module.Types.addInteger(8);
      semir::TypeId bytes = Module.Types.addArray(
          byte, size > 0 ? static_cast<uint64_t>(size) : 1);
      fields.clear();
      fields.push_back(bytes);
    }
    semir::TypeId record =
        Module.Types.addStruct(fields, false, semir::NameId());
    CRecordTypes[key] = record;
    return record;
  }
  default:
    return Module.Types.addInteger(32);
  }
}

void Sema::Impl::classifyCAbi(CXType type, uint64_t offset,
                              CAbiClassInfo &info) {
  type = clang_getCanonicalType(type);
  uint64_t size =
      static_cast<uint64_t>(std::max<long long>(0, clang_Type_getSizeOf(type)));
  size_t first = static_cast<size_t>(offset / 8);
  size_t last =
      static_cast<size_t>((offset + std::max<uint64_t>(size, 1) - 1) / 8);
  if (info.Classes.size() <= last) {
    info.Classes.resize(last + 1, CAbiClass::None);
    info.FloatCounts.resize(last + 1, 0);
    info.DoubleCounts.resize(last + 1, 0);
    info.Coverage.resize(last + 1, 0);
  }
  auto cover = [&]() {
    for (size_t i = first; i <= last; ++i) {
      uint64_t chunkStart = i * 8;
      uint64_t end = std::min<uint64_t>(offset + std::max<uint64_t>(size, 1),
                                        chunkStart + 8);
      if (end > chunkStart)
        info.Coverage[i] =
            std::max<uint64_t>(info.Coverage[i], end - chunkStart);
    }
  };
  auto merge = [](CAbiClass lhs, CAbiClass rhs) {
    if (lhs == CAbiClass::Memory || rhs == CAbiClass::Memory)
      return CAbiClass::Memory;
    if (lhs == CAbiClass::None)
      return rhs;
    if (rhs == CAbiClass::None)
      return lhs;
    if (lhs == CAbiClass::Integer || rhs == CAbiClass::Integer)
      return CAbiClass::Integer;
    return CAbiClass::SSE;
  };
  switch (type.kind) {
  case CXType_Float:
  case CXType_Double: {
    cover();
    for (size_t i = first; i <= last; ++i)
      info.Classes[i] = merge(info.Classes[i], CAbiClass::SSE);
    if (type.kind == CXType_Float)
      ++info.FloatCounts[first];
    else
      ++info.DoubleCounts[first];
    return;
  }
  case CXType_LongDouble:
  case CXType_Complex:
  case CXType_Float128:
    info.Unsupported = true;
    return;
  case CXType_Record: {
    CXCursor declaration = clang_getTypeDeclaration(type);
    bool isUnion = clang_getCursorKind(declaration) == CXCursor_UnionDecl;
    struct Context {
      Sema::Impl *Self;
      uint64_t Offset;
      bool IsUnion;
      CAbiClassInfo *Info;
    } context{this, offset, isUnion, &info};
    auto visitor = [](CXCursor cursor, CXClientData data) {
      Context &context = *static_cast<Context *>(data);
      uint64_t fieldOffset = context.Offset;
      if (!context.IsUnion) {
        long long bits = clang_Cursor_getOffsetOfField(cursor);
        if (bits < 0) {
          context.Info->Unsupported = true;
          return CXVisit_Continue;
        }
        fieldOffset += static_cast<uint64_t>(bits) / 8;
      }
      if (clang_Cursor_isBitField(cursor)) {
        size_t index = static_cast<size_t>(fieldOffset / 8);
        if (context.Info->Classes.size() <= index) {
          context.Info->Classes.resize(index + 1, CAbiClass::None);
          context.Info->FloatCounts.resize(index + 1, 0);
          context.Info->DoubleCounts.resize(index + 1, 0);
          context.Info->Coverage.resize(index + 1, 0);
        }
        context.Info->Coverage[index] = 8;
        context.Info->Classes[index] = CAbiClass::Integer;
        return CXVisit_Continue;
      }
      context.Self->classifyCAbi(clang_getCursorType(cursor), fieldOffset,
                                 *context.Info);
      return CXVisit_Continue;
    };
    clang_Type_visitFields(type, visitor, &context);
    return;
  }
  case CXType_ConstantArray:
  case CXType_IncompleteArray:
  case CXType_VariableArray: {
    CXType element = clang_getArrayElementType(type);
    long long count = clang_getArraySize(type);
    uint64_t elementSize = static_cast<uint64_t>(
        std::max<long long>(0, clang_Type_getSizeOf(element)));
    if (count < 0 || elementSize == 0) {
      info.Unsupported = true;
      return;
    }
    for (long long i = 0; i < count; ++i)
      classifyCAbi(element, offset + static_cast<uint64_t>(i) * elementSize,
                   info);
    return;
  }
  case CXType_Elaborated:
    classifyCAbi(clang_Type_getNamedType(type), offset, info);
    return;
  case CXType_Attributed:
    classifyCAbi(clang_Type_getModifiedType(type), offset, info);
    return;
  case CXType_Pointer:
  case CXType_BlockPointer:
  case CXType_MemberPointer:
  case CXType_Enum:
  case CXType_Bool:
  case CXType_Char_S:
  case CXType_Char_U:
  case CXType_SChar:
  case CXType_UChar:
  case CXType_Short:
  case CXType_UShort:
  case CXType_Int:
  case CXType_UInt:
  case CXType_Long:
  case CXType_ULong:
  case CXType_LongLong:
  case CXType_ULongLong:
  case CXType_Int128:
  case CXType_UInt128:
    cover();
    for (size_t i = first; i <= last; ++i)
      info.Classes[i] = merge(info.Classes[i], CAbiClass::Integer);
    return;
  default:
    info.Unsupported = true;
    return;
  }
}

Sema::Impl::CAbiTarget Sema::Impl::cAbiTarget() const {
  std::string target = Options.TargetTriple;
  if (target.empty())
    target = llvm::sys::getDefaultTargetTriple();
  llvm::Triple triple(target);
  if (triple.isX86())
    return CAbiTarget::X86_64;
  if (triple.isAArch64())
    return CAbiTarget::AArch64;
  if (triple.isRISCV())
    return CAbiTarget::RISCV64;
  return CAbiTarget::Other;
}

bool Sema::Impl::collectCAbiLeaves(CXType type, uint64_t offset,
                                   llvm::SmallVectorImpl<CAbiLeaf> &leaves,
                                   unsigned depth) {
  if (depth > 32)
    return false;
  type = clang_getCanonicalType(type);
  uint64_t size =
      static_cast<uint64_t>(std::max<long long>(0, clang_Type_getSizeOf(type)));
  auto addLeaf = [&](CXType leaf) {
    CAbiLeaf entry;
    entry.Type = leaf;
    entry.Offset = offset;
    entry.Size = static_cast<uint64_t>(
        std::max<long long>(0, clang_Type_getSizeOf(leaf)));
    leaves.push_back(entry);
  };
  switch (type.kind) {
  case CXType_Float:
  case CXType_Double:
  case CXType_Int:
  case CXType_UInt:
  case CXType_Short:
  case CXType_UShort:
  case CXType_Long:
  case CXType_ULong:
  case CXType_LongLong:
  case CXType_ULongLong:
  case CXType_Int128:
  case CXType_UInt128:
  case CXType_Char_S:
  case CXType_Char_U:
  case CXType_SChar:
  case CXType_UChar:
  case CXType_Bool:
  case CXType_Enum:
  case CXType_Pointer:
  case CXType_BlockPointer:
  case CXType_MemberPointer:
    addLeaf(type);
    return true;
  case CXType_Record: {
    CXCursor declaration = clang_getTypeDeclaration(type);
    if (clang_getCursorKind(declaration) == CXCursor_UnionDecl)
      return false;
    struct Context {
      Sema::Impl *Self;
      uint64_t Offset;
      llvm::SmallVectorImpl<CAbiLeaf> *Leaves;
      bool Supported;
    } context{this, offset, &leaves, true};
    auto visitor = [](CXCursor cursor, CXClientData data) {
      Context &context = *static_cast<Context *>(data);
      if (clang_Cursor_isBitField(cursor)) {
        context.Supported = false;
        return CXVisit_Continue;
      }
      long long bits = clang_Cursor_getOffsetOfField(cursor);
      if (bits < 0) {
        context.Supported = false;
        return CXVisit_Continue;
      }
      if (!context.Self->collectCAbiLeaves(clang_getCursorType(cursor),
                                           context.Offset +
                                               static_cast<uint64_t>(bits) / 8,
                                           *context.Leaves, 0))
        context.Supported = false;
      return CXVisit_Continue;
    };
    clang_Type_visitFields(type, visitor, &context);
    return context.Supported;
  }
  case CXType_ConstantArray:
  case CXType_IncompleteArray:
  case CXType_VariableArray: {
    CXType element = clang_getArrayElementType(type);
    long long count = clang_getArraySize(type);
    uint64_t elementSize = static_cast<uint64_t>(
        std::max<long long>(0, clang_Type_getSizeOf(element)));
    if (count < 0 || elementSize == 0)
      return false;
    for (long long i = 0; i < count; ++i)
      if (!collectCAbiLeaves(element,
                             offset + static_cast<uint64_t>(i) * elementSize,
                             leaves, depth + 1))
        return false;
    return true;
  }
  case CXType_Elaborated:
    return collectCAbiLeaves(clang_Type_getNamedType(type), offset, leaves,
                             depth + 1);
  case CXType_Attributed:
    return collectCAbiLeaves(clang_Type_getModifiedType(type), offset, leaves,
                             depth + 1);
  default:
    (void)size;
    return false;
  }
}

Sema::Impl::CAbiInfo Sema::Impl::classifyCAggregate(CXType type, bool isReturn,
                                                    semir::TypeId logical) {
  CAbiInfo info;
  info.LogicalType = logical.isValid() ? logical : convertCType(type);
  CXType canonical = clang_getCanonicalType(type);
  if (canonical.kind != CXType_Record && canonical.kind != CXType_Complex)
    return info;
  info.Aggregate = true;
  info.Size = static_cast<uint64_t>(
      std::max<long long>(0, clang_Type_getSizeOf(canonical)));
  info.Align = static_cast<uint64_t>(
      std::max<long long>(1, clang_Type_getAlignOf(canonical)));
  if (info.Size == 0) {
    info.Supported = false;
    return info;
  }
  info.StorageSize = info.Size;

  auto setMemoryAbi = [&]() {
    if (isReturn) {
      info.SRet = true;
      info.AbiReturn = Module.VoidType;
    } else {
      info.ByVal = true;
    }
  };
  auto setIntegerCoercion = [&](uint64_t size) {
    semir::TypeId part;
    if (size <= 8) {
      part = Module.Types.addInteger(static_cast<unsigned>(size * 8));
    } else {
      semir::TypeId i64 = Module.Types.addInteger(64);
      part = Module.Types.addArray(i64, 2);
      info.StorageSize = std::max<uint64_t>(info.StorageSize, 16);
    }
    info.ParamParts.push_back(CAbiPart{part, 0});
    if (isReturn) {
      info.ReturnParts.push_back(CAbiPart{part, 0});
      info.AbiReturn = part;
    }
  };
  auto addStructReturn = [&]() {
    if (!isReturn)
      return;
    if (info.ReturnParts.size() == 1) {
      info.AbiReturn = info.ReturnParts[0].Type;
      return;
    }
    llvm::SmallVector<semir::TypeId, 2> types;
    for (const CAbiPart &part : info.ReturnParts)
      types.push_back(part.Type);
    info.AbiReturn = Module.Types.addStruct(types, false, semir::NameId());
  };

  CAbiTarget target = cAbiTarget();
  if (target == CAbiTarget::X86_64) {
    CAbiClassInfo classes;
    classifyCAbi(canonical, 0, classes);
    if (classes.Unsupported || classes.Classes.empty()) {
      info.Supported = false;
      return info;
    }
    for (size_t i = 0; i != classes.Classes.size(); ++i) {
      if (classes.Classes[i] == CAbiClass::Memory ||
          classes.Classes[i] == CAbiClass::None) {
        info.Supported = false;
        return info;
      }
    }
    if (info.Size > 16) {
      setMemoryAbi();
      return info;
    }

    semir::TypeId floatType = Module.Types.addFloat(semir::FloatKind::Float);
    semir::TypeId doubleType = Module.Types.addFloat(semir::FloatKind::Double);
    auto chunkType = [&](size_t index) -> semir::TypeId {
      CAbiClass kind = classes.Classes[index];
      if (kind == CAbiClass::Integer) {
        uint64_t bytes = info.Size - index * 8;
        if (classes.Classes.size() > 1 && classes.Coverage[index] != 0)
          bytes = std::min<uint64_t>(bytes, classes.Coverage[index]);
        unsigned bits = static_cast<unsigned>(
            std::max<uint64_t>(8, std::min<uint64_t>(64, bytes * 8)));
        return Module.Types.addInteger(bits);
      }
      if (classes.DoubleCounts[index] != 0)
        return doubleType;
      if (classes.FloatCounts[index] >= 2)
        return Module.Types.addVector(floatType, 2, false);
      return floatType;
    };
    for (size_t i = 0; i != classes.Classes.size(); ++i) {
      CAbiPart part{chunkType(i), i * 8};
      info.ParamParts.push_back(part);
      info.ReturnParts.push_back(part);
    }
    addStructReturn();
    return info;
  }

  llvm::SmallVector<CAbiLeaf, 8> leaves;
  bool leavesSupported = collectCAbiLeaves(canonical, 0, leaves);
  if (target == CAbiTarget::AArch64) {
    if (leavesSupported && !leaves.empty() && leaves.size() <= 4) {
      bool homogeneous = true;
      CXType element = clang_getCanonicalType(leaves[0].Type);
      bool floating =
          element.kind == CXType_Float || element.kind == CXType_Double;
      for (const CAbiLeaf &leaf : leaves) {
        CXType leafType = clang_getCanonicalType(leaf.Type);
        if (!clang_equalTypes(leafType, element) ||
            leaf.Type.kind != element.kind)
          homogeneous = false;
      }
      uint64_t elementSize = static_cast<uint64_t>(
          std::max<long long>(0, clang_Type_getSizeOf(element)));
      if (floating && homogeneous && elementSize != 0 &&
          info.Size == elementSize * leaves.size()) {
        semir::TypeId elementType = convertCType(element);
        semir::TypeId array = Module.Types.addArray(elementType, leaves.size());
        info.ParamParts.push_back(CAbiPart{array, 0});
        info.StorageSize =
            std::max<uint64_t>(info.StorageSize, elementSize * leaves.size());
        info.AlignStack = true;
        if (isReturn)
          info.AbiReturn = info.LogicalType;
        return info;
      }
    }
    if (info.Size > 16) {
      setMemoryAbi();
      return info;
    }
    setIntegerCoercion(info.Size);
    return info;
  }

  if (target == CAbiTarget::RISCV64) {
    bool hasFloating = false;
    for (const CAbiLeaf &leaf : leaves) {
      CXType leafType = clang_getCanonicalType(leaf.Type);
      hasFloating |=
          leafType.kind == CXType_Float || leafType.kind == CXType_Double;
    }
    if (leavesSupported && !leaves.empty() && leaves.size() <= 2 &&
        hasFloating && info.Size <= 16) {
      for (const CAbiLeaf &leaf : leaves) {
        CAbiPart part{convertCType(leaf.Type), leaf.Offset};
        info.ParamParts.push_back(part);
        info.ReturnParts.push_back(part);
        info.StorageSize =
            std::max<uint64_t>(info.StorageSize, leaf.Offset + leaf.Size);
      }
      addStructReturn();
      return info;
    }
    if (info.Size > 16) {
      setMemoryAbi();
      return info;
    }
    setIntegerCoercion(info.Size);
    return info;
  }

  if (info.Size > 16) {
    setMemoryAbi();
    return info;
  }
  setIntegerCoercion(info.Size);
  return info;
}

bool Sema::Impl::isCAbiAggregate(semir::TypeId type) const {
  semir::TypeKind kind = Module.Types.get(type).Kind;
  return kind == semir::TypeKind::Struct || kind == semir::TypeKind::Array ||
         kind == semir::TypeKind::Vector;
}

bool Sema::Impl::buildCAbiSource(semir::TypeId returnType,
                                 llvm::ArrayRef<semir::TypeId> params,
                                 std::string &source, std::string &error) {
  llvm::DenseMap<uint32_t, std::string> names;
  std::string declarations;
  unsigned counter = 0;
  bool supported = true;

  auto fail = [&](llvm::StringRef message) {
    if (supported)
      error = message.str();
    supported = false;
    return std::string("void");
  };
  std::function<std::string(semir::TypeId)> typeName =
      [&](semir::TypeId id) -> std::string {
    if (!supported)
      return "void";
    const semir::Type &type = Module.Types.get(id);
    switch (type.Kind) {
    case semir::TypeKind::Void:
      return "void";
    case semir::TypeKind::Integer:
      switch (type.Data0) {
      case 1:
        return "_Bool";
      case 8:
        return "signed char";
      case 16:
        return "short";
      case 32:
        return "int";
      case 64:
        return "long long";
      case 128:
        return "__int128";
      default:
        return fail("C export does not support integer width i" +
                    llvm::Twine(type.Data0).str());
      }
    case semir::TypeKind::Float:
      switch (static_cast<semir::FloatKind>(type.Data0)) {
      case semir::FloatKind::Float:
        return "float";
      case semir::FloatKind::Double:
        return "double";
      case semir::FloatKind::X86_FP80:
        return "long double";
      default:
        return fail("C export does not support this floating-point type");
      }
    case semir::TypeKind::Pointer:
      return "void *";
    case semir::TypeKind::Array: {
      std::string element = typeName(semir::TypeId(type.Data0));
      if (!supported)
        return "void";
      std::string name = "__pllvm_abi_array_" + llvm::Twine(counter++).str();
      declarations += "typedef " + element + " " + name + "[" +
                      llvm::Twine(type.Data1).str() + "];\n";
      return name;
    }
    case semir::TypeKind::Struct: {
      if (type.Flags & 2)
        return fail("C export does not support opaque structs");
      auto existing = names.find(id.getRawEncoding());
      if (existing != names.end())
        return existing->second;
      std::string name = "__pllvm_abi_struct_" + llvm::Twine(counter++).str();
      names[id.getRawEncoding()] = name;
      llvm::ArrayRef<semir::TypeId> fields =
          Module.Types.getTypeList(type.Data0, type.Data1);
      if (fields.empty())
        return fail("C export does not support empty structs");
      llvm::SmallVector<std::string, 4> fieldNames;
      for (semir::TypeId field : fields)
        fieldNames.push_back(typeName(field));
      if (!supported)
        return "void";
      bool packed = (type.Flags & 1) != 0;
      if (packed)
        declarations += "#pragma pack(push, 1)\n";
      declarations += "typedef struct { ";
      for (size_t i = 0; i != fieldNames.size(); ++i) {
        if (i)
          declarations += " ";
        declarations += fieldNames[i] + " f" + llvm::Twine(i).str() + ";";
      }
      declarations += " } " + name + ";\n";
      if (packed)
        declarations += "#pragma pack(pop)\n";
      return name;
    }
    case semir::TypeKind::Vector:
      return fail("C export does not support vector types");
    default:
      return fail("C export does not support this type");
    }
  };

  semir::TypeKind returnKind = Module.Types.get(returnType).Kind;
  if (returnKind == semir::TypeKind::Array ||
      returnKind == semir::TypeKind::Vector) {
    error = "C export does not support array or vector returns";
    return false;
  }
  std::string returnName = typeName(returnType);
  if (!supported) {
    source = declarations;
    return false;
  }
  std::string signature = returnName + " __pllvm_export_abi(";
  if (params.empty())
    signature += "void";
  for (size_t i = 0; i != params.size(); ++i) {
    semir::TypeKind kind = Module.Types.get(params[i]).Kind;
    if (kind == semir::TypeKind::Array || kind == semir::TypeKind::Vector) {
      error = "C export does not support array or vector parameters";
      source = declarations;
      return false;
    }
    if (i)
      signature += ", ";
    signature += typeName(params[i]) + " p" + llvm::Twine(i).str();
  }
  if (!supported) {
    source = declarations;
    return false;
  }
  signature += ");\n";
  source = declarations + signature;
  return true;
}

bool Sema::Impl::classifyCAbiSignature(
    semir::TypeId returnType, llvm::ArrayRef<semir::TypeId> params,
    CAbiInfo &returnAbi, llvm::SmallVectorImpl<CAbiInfo> &parameterAbi) {
  llvm::SmallVector<semir::TypeId, 0> logicalParams(params.begin(),
                                                    params.end());
  returnAbi = CAbiInfo();
  returnAbi.LogicalType = returnType;
  parameterAbi.clear();
  parameterAbi.resize(logicalParams.size());
  for (size_t i = 0; i != logicalParams.size(); ++i)
    parameterAbi[i].LogicalType = logicalParams[i];
  bool aggregate = isCAbiAggregate(returnType);
  for (semir::TypeId param : logicalParams)
    aggregate |= isCAbiAggregate(param);
  if (!aggregate)
    return true;

  std::string source;
  std::string error;
  if (!buildCAbiSource(returnType, logicalParams, source, error)) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot export C ABI signature: " + error});
    return false;
  }

  std::string triple = Options.TargetTriple;
  if (triple.empty())
    triple = llvm::sys::getDefaultTargetTriple();
  std::string target = "-target";
  llvm::SmallVector<const char *, 8> arguments;
  arguments.push_back("-x");
  arguments.push_back("c-header");
  arguments.push_back(target.c_str());
  arguments.push_back(triple.c_str());
  arguments.push_back("-std=c11");

  CXIndex index = clang_createIndex(0, 0);
  CXUnsavedFile unsaved{"pllvm_c_export.c", source.c_str(), source.size()};
  CXTranslationUnit unit = clang_parseTranslationUnit(
      index, unsaved.Filename, arguments.data(),
      static_cast<int>(arguments.size()), &unsaved, 1, CXTranslationUnit_None);
  if (!unit) {
    clang_disposeIndex(index);
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot classify the C ABI of an exported function"});
    return false;
  }

  struct Context {
    CXCursor Function;
  } context;
  context.Function = clang_getNullCursor();
  auto visitor = [](CXCursor cursor, CXCursor, CXClientData data) {
    Context &context = *static_cast<Context *>(data);
    if (clang_getCursorKind(cursor) != CXCursor_FunctionDecl)
      return CXChildVisit_Continue;
    CXString spelling = clang_getCursorSpelling(cursor);
    bool match =
        llvm::StringRef(clang_getCString(spelling)) == "__pllvm_export_abi";
    clang_disposeString(spelling);
    if (!match)
      return CXChildVisit_Continue;
    context.Function = cursor;
    return CXChildVisit_Break;
  };
  clang_visitChildren(clang_getTranslationUnitCursor(unit), visitor, &context);

  bool supported = !clang_Cursor_isNull(context.Function);
  if (supported) {
    CXType functionType = clang_getCursorType(context.Function);
    returnAbi =
        classifyCAggregate(clang_getResultType(functionType), true, returnType);
    supported &= returnAbi.Supported;
    int argumentCount = clang_getNumArgTypes(functionType);
    supported &= argumentCount == static_cast<int>(logicalParams.size());
    for (int i = 0; supported && i < argumentCount; ++i) {
      parameterAbi[i] = classifyCAggregate(clang_getArgType(functionType, i),
                                           false, logicalParams[i]);
      supported &= parameterAbi[i].Supported;
    }
  }
  if (!supported) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"unsupported C ABI for an exported aggregate"});
  }

  unsigned diagnosticCount = clang_getNumDiagnostics(unit);
  for (unsigned i = 0; i != diagnosticCount; ++i) {
    CXDiagnostic diagnostic = clang_getDiagnostic(unit, i);
    if (clang_getDiagnosticSeverity(diagnostic) >= CXDiagnostic_Error) {
      CXString message = clang_getDiagnosticSpelling(diagnostic);
      Diagnostics.report(
          DiagnosticID::err_c_abi, SourceLocation(),
          {std::string("C ABI classifier: ") + clang_getCString(message)});
      clang_disposeString(message);
    }
    clang_disposeDiagnostic(diagnostic);
  }
  clang_disposeTranslationUnit(unit);
  clang_disposeIndex(index);
  return supported;
}

semir::AttributeId Sema::Impl::makeCAbiExtensionAttribute(semir::TypeId type) {
  const semir::Type &record = Module.Types.get(type);
  if (record.Kind != semir::TypeKind::Integer)
    return semir::AttributeId();
  llvm::StringRef name;
  switch (cAbiTarget()) {
  case CAbiTarget::RISCV64:
    if (record.Data0 == 1)
      name = "zeroext";
    else if (record.Data0 > 1 && record.Data0 < 32)
      name = "signext";
    break;
  case CAbiTarget::X86_64:
    if (record.Data0 == 1)
      name = "zeroext";
    break;
  case CAbiTarget::AArch64:
  case CAbiTarget::Other:
    break;
  }
  if (name.empty())
    return semir::AttributeId();
  semir::Attribute attribute;
  attribute.Kind = semir::AttributeKind::Enum;
  attribute.Name = Module.Names.add(name);
  return Module.Attributes.add(attribute);
}

semir::AttributeId Sema::Impl::makeCImportExtensionAttribute(CXType type,
                                                             bool parameter) {
  type = clang_getCanonicalType(type);
  CAbiTarget target = cAbiTarget();
  llvm::StringRef name;
  auto signedInteger = [&](bool isSigned) {
    if (target == CAbiTarget::RISCV64)
      name = isSigned ? "signext" : "zeroext";
  };
  switch (type.kind) {
  case CXType_Bool:
    if (target == CAbiTarget::RISCV64 ||
        (target == CAbiTarget::X86_64 && !parameter))
      name = "zeroext";
    break;
  case CXType_Char_S:
  case CXType_SChar:
  case CXType_Short:
    signedInteger(true);
    break;
  case CXType_Char_U:
  case CXType_UChar:
  case CXType_UShort:
    signedInteger(false);
    break;
  default:
    break;
  }
  if (name.empty())
    return semir::AttributeId();
  semir::Attribute attribute;
  attribute.Kind = semir::AttributeKind::Enum;
  attribute.Name = Module.Names.add(name);
  return Module.Attributes.add(attribute);
}

void Sema::Impl::addTargetExtensionAttributes(semir::Function &function) {
  if (function.IsDeclaration || function.HasCExport)
    return;
  CAbiTarget target = cAbiTarget();
  auto hasExtension = [&](llvm::ArrayRef<semir::AttributeId> attrs) {
    for (semir::AttributeId id : attrs) {
      llvm::StringRef name = Module.Names.get(Module.Attributes.get(id).Name);
      if (name == "signext" || name == "zeroext")
        return true;
    }
    return false;
  };
  auto add = [&](llvm::SmallVectorImpl<semir::AttributeId> &attrs,
                 semir::TypeId type, bool parameter) {
    const semir::Type &record = Module.Types.get(type);
    if (record.Kind != semir::TypeKind::Integer || hasExtension(attrs))
      return;
    llvm::StringRef name;
    if (target == CAbiTarget::RISCV64) {
      if (record.Data0 == 1)
        name = "zeroext";
      else if (record.Data0 > 1 && record.Data0 < 32)
        name = "signext";
    } else if (target == CAbiTarget::X86_64 && !parameter &&
               record.Data0 == 1) {
      name = "zeroext";
    }
    if (name.empty())
      return;
    semir::Attribute attribute;
    attribute.Kind = semir::AttributeKind::Enum;
    attribute.Name = Module.Names.add(name);
    attrs.push_back(Module.Attributes.add(attribute));
  };
  const semir::Type &functionType = Module.Types.get(function.Type);
  add(function.ReturnAttributes, semir::TypeId(functionType.Data0), false);
  function.ParamAttributes.resize(function.Params.size());
  for (size_t i = 0; i != function.Params.size(); ++i) {
    semir::TypeId type = Module.Values.get(function.Params[i]).Type;
    add(function.ParamAttributes[i], type, true);
  }
}

void Sema::Impl::createCExportWrapper(semir::FunctionId sourceId,
                                      llvm::ArrayRef<CAbiInfo> parameterAbi,
                                      CAbiInfo returnAbi) {
  semir::Function &source = Module.Functions[sourceId.getRawEncoding()];
  std::string sourceName = Module.Names.get(source.Name).str();
  std::string exportName = source.CExportName.isValid()
                               ? Module.Names.get(source.CExportName).str()
                               : sourceName;
  const semir::Type sourceFunctionType = Module.Types.get(source.Type);
  semir::TypeId logicalReturn(sourceFunctionType.Data0);
  llvm::SmallVector<semir::TypeId, 0> logicalParams(
      Module.Types
          .getTypeList(sourceFunctionType.Data1, sourceFunctionType.Data2)
          .begin(),
      Module.Types
          .getTypeList(sourceFunctionType.Data1, sourceFunctionType.Data2)
          .end());
  bool varArg = (sourceFunctionType.Flags & 1) != 0;

  semir::TypeId sourceType = source.Type;
  static unsigned exportCounter = 0;
  std::string internalName =
      "__pllvm_c_export_" + std::to_string(exportCounter++) + "_" + sourceName;
  source.Name = Module.Names.add(internalName);
  source.Link = semir::Linkage::Internal;
  source.CExportName = Module.Names.add(exportName);

  llvm::SmallVector<semir::TypeId, 8> abiParams;
  if (returnAbi.SRet)
    abiParams.push_back(Module.Types.addPointer(logicalReturn, 0));
  for (const CAbiInfo &info : parameterAbi) {
    if (!info.Aggregate)
      abiParams.push_back(info.LogicalType);
    else if (info.ByVal)
      abiParams.push_back(Module.Types.addPointer(info.LogicalType, 0));
    else
      for (const CAbiPart &part : info.ParamParts)
        abiParams.push_back(part.Type);
  }
  semir::TypeId abiReturn =
      returnAbi.Aggregate ? returnAbi.AbiReturn : returnAbi.LogicalType;
  semir::TypeId abiType =
      Module.Types.addFunction(abiReturn, abiParams, varArg);

  semir::Function wrapper;
  wrapper.Name = Module.Names.add(exportName);
  wrapper.Type = abiType;
  wrapper.Link = semir::Linkage::External;
  wrapper.IsDeclaration = false;
  wrapper.IsExternal = true;
  semir::FunctionId wrapperId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(wrapper);
  semir::Function &stored = Module.Functions[wrapperId.getRawEncoding()];
  for (size_t i = 0; i != abiParams.size(); ++i) {
    semir::ValueId value = Module.Values.add(
        semir::ValueKind::Argument, abiParams[i], static_cast<uint32_t>(i));
    stored.Params.push_back(value);
    stored.ParamNames.push_back(Module.Names.add("arg" + std::to_string(i)));
    stored.ParamAttributes.emplace_back();
  }
  semir::BlockId blockId =
      Module.Blocks.add(Module.Names.add("entry"), wrapperId);
  stored.Blocks.push_back(blockId);

  auto addInstruction = [&](semir::Opcode opcode, semir::TypeId type,
                            llvm::ArrayRef<semir::ValueId> operands,
                            uint32_t extra0 = 0) {
    semir::InstId inst = Module.Insts.add(opcode, type, operands, NodeId());
    Module.Insts.getExtra(inst).Extra0 = extra0;
    Module.Blocks.addInstruction(blockId, inst);
    if (type.isValid() &&
        Module.Types.get(type).Kind != semir::TypeKind::Void) {
      semir::ValueId value = Module.Values.add(semir::ValueKind::Instruction,
                                               type, inst.getRawEncoding());
      return std::make_pair(inst, value);
    }
    return std::make_pair(inst, semir::ValueId());
  };
  auto integerConstant = [&](semir::TypeId type, uint64_t value) {
    semir::ConstantId constant = Module.Constants.addInteger(
        type, llvm::APInt(Module.Types.get(type).Data0, value));
    return Module.Values.add(semir::ValueKind::Constant, type,
                             constant.getRawEncoding());
  };
  auto makeAlloca = [&](semir::TypeId type, uint64_t alignment) {
    semir::TypeId pointer = Module.Types.addPointer(type, 0);
    auto result = addInstruction(semir::Opcode::Alloca, pointer, {},
                                 type.getRawEncoding());
    Module.Insts.getExtra(result.first).Alignment =
        static_cast<uint32_t>(std::max<uint64_t>(alignment, 1));
    return result.second;
  };
  auto makeAggregateAlloca = [&](semir::TypeId logical, uint64_t alignment,
                                 uint64_t storageSize) {
    if (storageSize <= getTypeSize(logical))
      return makeAlloca(logical, std::max<uint64_t>(alignment, 8));
    semir::TypeId byte = Module.Types.addInteger(8);
    semir::TypeId storage = Module.Types.addArray(byte, storageSize);
    return makeAlloca(storage, std::max<uint64_t>(alignment, 8));
  };
  auto store = [&](semir::ValueId value, semir::ValueId pointer) {
    addInstruction(semir::Opcode::Store, Module.VoidType, {value, pointer});
  };
  auto load = [&](semir::TypeId type, semir::ValueId pointer) {
    return addInstruction(semir::Opcode::Load, type, {pointer}).second;
  };
  semir::TypeId i8Type = Module.Types.addInteger(8);
  auto gep = [&](semir::ValueId pointer, uint64_t offset) {
    semir::ValueId index = integerConstant(Module.Types.addInteger(64), offset);
    semir::TypeId pointerType = Module.Types.addPointer(i8Type, 0);
    return addInstruction(semir::Opcode::GetElementPtr, pointerType,
                          {pointer, index}, i8Type.getRawEncoding())
        .second;
  };

  size_t abiIndex = 0;
  auto addAttribute = [&](size_t index, semir::AttributeKind kind,
                          llvm::StringRef name, semir::TypeId type,
                          uint64_t value) {
    if (index >= stored.ParamAttributes.size())
      return;
    semir::Attribute attribute;
    attribute.Kind = kind;
    attribute.Name = Module.Names.add(name);
    attribute.Type = type;
    attribute.Value = value;
    stored.ParamAttributes[index].push_back(Module.Attributes.add(attribute));
  };
  if (returnAbi.SRet) {
    addAttribute(abiIndex, semir::AttributeKind::Type, "sret", logicalReturn,
                 0);
    addAttribute(abiIndex, semir::AttributeKind::Integer, "align",
                 semir::TypeId(), returnAbi.Align);
    ++abiIndex;
  }
  for (const CAbiInfo &info : parameterAbi) {
    if (info.Aggregate && info.ByVal) {
      addAttribute(abiIndex, semir::AttributeKind::Type, "byval",
                   info.LogicalType, 0);
      addAttribute(abiIndex, semir::AttributeKind::Integer, "align",
                   semir::TypeId(), info.Align);
    }
    if (info.AlignStack)
      addAttribute(abiIndex, semir::AttributeKind::Integer, "alignstack",
                   semir::TypeId(), 8);
    if (!info.Aggregate) {
      semir::AttributeId extension =
          makeCAbiExtensionAttribute(info.LogicalType);
      if (extension.isValid() && abiIndex < stored.ParamAttributes.size())
        stored.ParamAttributes[abiIndex].push_back(extension);
    }
    abiIndex += info.Aggregate && !info.ByVal ? info.ParamParts.size() : 1;
  }
  if (!returnAbi.Aggregate) {
    semir::AttributeId extension =
        makeCAbiExtensionAttribute(returnAbi.LogicalType);
    if (extension.isValid())
      stored.ReturnAttributes.push_back(extension);
  }

  llvm::SmallVector<semir::ValueId, 8> callArguments;
  abiIndex = returnAbi.SRet ? 1 : 0;
  for (size_t i = 0; i != logicalParams.size(); ++i) {
    const CAbiInfo &info = parameterAbi[i];
    if (!info.Aggregate) {
      callArguments.push_back(stored.Params[abiIndex++]);
      continue;
    }
    if (info.ByVal) {
      callArguments.push_back(load(info.LogicalType, stored.Params[abiIndex]));
      ++abiIndex;
      continue;
    }
    semir::ValueId memory =
        makeAggregateAlloca(info.LogicalType, info.Align, info.StorageSize);
    for (const CAbiPart &part : info.ParamParts) {
      semir::ValueId pointer =
          part.Offset == 0 ? memory : gep(memory, part.Offset);
      store(stored.Params[abiIndex++], pointer);
    }
    callArguments.push_back(load(info.LogicalType, memory));
  }

  semir::ValueId calleeValue = Module.Values.add(
      semir::ValueKind::Constant, sourceType,
      Module.Constants.addFunction(sourceType, sourceId).getRawEncoding());
  llvm::SmallVector<semir::ValueId, 8> callOperands;
  callOperands.push_back(calleeValue);
  callOperands.append(callArguments.begin(), callArguments.end());
  auto call = addInstruction(semir::Opcode::Call, logicalReturn, callOperands);
  Module.Insts.getExtra(call.first).Extra0 = sourceType.getRawEncoding();
  Module.Insts.getExtra(call.first).Extra1 =
      static_cast<uint32_t>(callArguments.size());

  auto returnVoid = [&]() {
    addInstruction(semir::Opcode::Ret, Module.VoidType, {});
  };
  if (returnAbi.SRet) {
    store(call.second, stored.Params[0]);
    returnVoid();
  } else if (returnAbi.Aggregate) {
    if (returnAbi.ReturnParts.empty()) {
      addInstruction(semir::Opcode::Ret, Module.VoidType, {call.second});
    } else {
      semir::ValueId memory = makeAggregateAlloca(
          returnAbi.LogicalType, returnAbi.Align, returnAbi.StorageSize);
      store(call.second, memory);
      if (returnAbi.ReturnParts.size() == 1) {
        const CAbiPart &part = returnAbi.ReturnParts[0];
        semir::ValueId pointer =
            part.Offset == 0 ? memory : gep(memory, part.Offset);
        semir::ValueId result = load(part.Type, pointer);
        addInstruction(semir::Opcode::Ret, Module.VoidType, {result});
      } else {
        semir::ValueId aggregate = Module.Values.add(
            semir::ValueKind::Constant, returnAbi.AbiReturn,
            Module.Constants
                .addSimple(semir::ConstantKind::Poison, returnAbi.AbiReturn)
                .getRawEncoding());
        for (size_t index = 0; index != returnAbi.ReturnParts.size(); ++index) {
          const CAbiPart &part = returnAbi.ReturnParts[index];
          semir::ValueId pointer =
              part.Offset == 0 ? memory : gep(memory, part.Offset);
          semir::ValueId element = load(part.Type, pointer);
          aggregate =
              addInstruction(semir::Opcode::InsertValue, returnAbi.AbiReturn,
                             {aggregate, element}, static_cast<uint32_t>(index))
                  .second;
        }
        addInstruction(semir::Opcode::Ret, Module.VoidType, {aggregate});
      }
    }
  } else if (Module.Types.get(logicalReturn).Kind == semir::TypeKind::Void) {
    returnVoid();
  } else {
    addInstruction(semir::Opcode::Ret, Module.VoidType, {call.second});
  }
}

void Sema::Impl::createCExportWrappers() {
  for (FunctionInfo &info : FunctionInfos) {
    if (!info.HasBody || !info.ID.isValid())
      continue;
    semir::Function &function = Module.Functions[info.ID.getRawEncoding()];
    if (!function.HasCExport || function.IsDeclaration)
      continue;
    std::string sourceName = Module.Names.get(function.Name).str();
    std::string exportName = function.CExportName.isValid()
                                 ? Module.Names.get(function.CExportName).str()
                                 : sourceName;
    if (llvm::StringRef(exportName).starts_with("_pllvm_")) {
      Diagnostics.report(DiagnosticID::err_reserved_symbol, SourceLocation(),
                         {exportName});
      continue;
    }
    auto existing = FunctionNames.find(exportName);
    if ((existing != FunctionNames.end() && existing->second != info.ID) ||
        GlobalNames.count(exportName) || AliasNames.contains(exportName) ||
        Comdats.count(exportName)) {
      Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                         {"C export name '" + exportName +
                          "' conflicts with an existing symbol"});
      continue;
    }
    if (!function.CExportName.isValid())
      function.CExportName = Module.Names.add(exportName);
    const semir::Type &functionType = Module.Types.get(function.Type);
    semir::TypeId returnType(functionType.Data0);
    llvm::ArrayRef<semir::TypeId> params =
        Module.Types.getTypeList(functionType.Data1, functionType.Data2);
    bool aggregate = isCAbiAggregate(returnType);
    for (semir::TypeId param : params)
      aggregate |= isCAbiAggregate(param);
    if ((functionType.Flags & 1) != 0 && aggregate) {
      Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                         {"cannot export variadic C function '" + exportName +
                          "' with aggregate parameters or return"});
      continue;
    }
    if (!aggregate) {
      if (exportName != sourceName)
        function.Name = Module.Names.add(exportName);
      semir::AttributeId returnExtension =
          makeCAbiExtensionAttribute(returnType);
      if (returnExtension.isValid())
        function.ReturnAttributes.push_back(returnExtension);
      for (size_t i = 0; i != params.size(); ++i) {
        semir::AttributeId extension = makeCAbiExtensionAttribute(params[i]);
        if (!extension.isValid())
          continue;
        if (function.ParamAttributes.size() <= i)
          function.ParamAttributes.resize(params.size());
        function.ParamAttributes[i].push_back(extension);
      }
      continue;
    }
    CAbiInfo returnAbi;
    llvm::SmallVector<CAbiInfo, 0> parameterAbi;
    if (!classifyCAbiSignature(returnType, params, returnAbi, parameterAbi))
      continue;
    createCExportWrapper(info.ID, parameterAbi, returnAbi);
  }
}

void Sema::Impl::createCAbiWrapper(semir::FunctionId realFunction,
                                   semir::TypeId realType,
                                   llvm::ArrayRef<semir::TypeId> logicalParams,
                                   llvm::ArrayRef<CAbiInfo> parameterAbi,
                                   CAbiInfo returnAbi,
                                   llvm::StringRef sourceName) {
  static unsigned wrapperCounter = 0;
  std::string wrapperName = "__pllvm_c_abi_" +
                            std::to_string(wrapperCounter++) + "_" +
                            sourceName.str();
  semir::Function wrapper;
  wrapper.Name = Module.Names.add(wrapperName);
  wrapper.Type =
      Module.Types.addFunction(returnAbi.LogicalType, logicalParams, false);
  wrapper.Link = semir::Linkage::Internal;
  semir::FunctionId wrapperId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(wrapper);
  semir::Function &stored = Module.Functions[wrapperId.getRawEncoding()];
  for (size_t i = 0; i != logicalParams.size(); ++i) {
    semir::ValueId value = Module.Values.add(
        semir::ValueKind::Argument, logicalParams[i], static_cast<uint32_t>(i));
    stored.Params.push_back(value);
    stored.ParamNames.push_back(Module.Names.add("arg" + std::to_string(i)));
    stored.ParamAttributes.emplace_back();
  }
  semir::BlockId blockId =
      Module.Blocks.add(Module.Names.add("entry"), wrapperId);
  stored.Blocks.push_back(blockId);

  auto addInstruction = [&](semir::Opcode opcode, semir::TypeId type,
                            llvm::ArrayRef<semir::ValueId> operands,
                            uint32_t extra0 = 0) {
    semir::InstId inst = Module.Insts.add(opcode, type, operands, NodeId());
    Module.Insts.getExtra(inst).Extra0 = extra0;
    Module.Blocks.addInstruction(blockId, inst);
    if (type.isValid() &&
        Module.Types.get(type).Kind != semir::TypeKind::Void) {
      semir::ValueId value = Module.Values.add(semir::ValueKind::Instruction,
                                               type, inst.getRawEncoding());
      return std::make_pair(inst, value);
    }
    return std::make_pair(inst, semir::ValueId());
  };
  auto integerConstant = [&](semir::TypeId type, uint64_t value) {
    semir::ConstantId constant = Module.Constants.addInteger(
        type, llvm::APInt(Module.Types.get(type).Data0, value));
    return Module.Values.add(semir::ValueKind::Constant, type,
                             constant.getRawEncoding());
  };
  auto makeAlloca = [&](semir::TypeId type, uint64_t alignment) {
    semir::TypeId pointer = Module.Types.addPointer(type, 0);
    auto result = addInstruction(semir::Opcode::Alloca, pointer, {},
                                 type.getRawEncoding());
    Module.Insts.getExtra(result.first).Alignment =
        static_cast<uint32_t>(std::max<uint64_t>(alignment, 1));
    return result.second;
  };
  auto makeAggregateAlloca = [&](semir::TypeId logical, uint64_t alignment,
                                 uint64_t storageSize) {
    if (storageSize <= getTypeSize(logical))
      return makeAlloca(logical, std::max<uint64_t>(alignment, 8));
    semir::TypeId byte = Module.Types.addInteger(8);
    semir::TypeId storage = Module.Types.addArray(byte, storageSize);
    return makeAlloca(storage, std::max<uint64_t>(alignment, 8));
  };
  auto store = [&](semir::ValueId value, semir::ValueId pointer) {
    addInstruction(semir::Opcode::Store, Module.VoidType, {value, pointer});
  };
  auto load = [&](semir::TypeId type, semir::ValueId pointer) {
    return addInstruction(semir::Opcode::Load, type, {pointer}).second;
  };
  semir::TypeId i8 = Module.Types.addInteger(8);
  auto gep = [&](semir::ValueId pointer, uint64_t offset) {
    semir::ValueId index = integerConstant(Module.Types.addInteger(64), offset);
    semir::TypeId pointerType = Module.Types.addPointer(i8, 0);
    return addInstruction(semir::Opcode::GetElementPtr, pointerType,
                          {pointer, index}, i8.getRawEncoding())
        .second;
  };

  llvm::SmallVector<semir::ValueId, 8> callArguments;
  if (returnAbi.SRet)
    callArguments.push_back(makeAggregateAlloca(
        returnAbi.LogicalType, returnAbi.Align, returnAbi.StorageSize));
  for (size_t i = 0; i != logicalParams.size(); ++i) {
    const CAbiInfo &abi = parameterAbi[i];
    if (!abi.Aggregate) {
      callArguments.push_back(stored.Params[i]);
      continue;
    }
    semir::ValueId memory =
        makeAggregateAlloca(abi.LogicalType, abi.Align, abi.StorageSize);
    store(stored.Params[i], memory);
    if (abi.ByVal) {
      callArguments.push_back(memory);
      continue;
    }
    for (const CAbiPart &part : abi.ParamParts) {
      semir::ValueId pointer =
          part.Offset == 0 ? memory : gep(memory, part.Offset);
      callArguments.push_back(load(part.Type, pointer));
    }
  }

  semir::Function &real = Module.Functions[realFunction.getRawEncoding()];
  semir::ValueId calleeValue = Module.Values.add(
      semir::ValueKind::Constant, real.Type,
      Module.Constants.addFunction(real.Type, realFunction).getRawEncoding());
  llvm::SmallVector<semir::ValueId, 8> callOperands;
  callOperands.push_back(calleeValue);
  callOperands.append(callArguments.begin(), callArguments.end());
  semir::TypeId callReturn =
      returnAbi.Aggregate ? returnAbi.AbiReturn : returnAbi.LogicalType;
  auto call = addInstruction(semir::Opcode::Call, callReturn, callOperands);
  Module.Insts.getExtra(call.first).Extra0 = realType.getRawEncoding();
  Module.Insts.getExtra(call.first).Extra1 =
      static_cast<uint32_t>(callArguments.size());

  if (returnAbi.SRet) {
    semir::ValueId result = load(returnAbi.LogicalType, callArguments[0]);
    addInstruction(semir::Opcode::Ret, Module.VoidType, {result});
  } else if (returnAbi.Aggregate) {
    if (returnAbi.ReturnParts.empty()) {
      addInstruction(semir::Opcode::Ret, Module.VoidType, {call.second});
    } else {
      semir::ValueId memory = makeAggregateAlloca(
          returnAbi.LogicalType, returnAbi.Align, returnAbi.StorageSize);
      if (returnAbi.ReturnParts.size() == 1) {
        const CAbiPart &part = returnAbi.ReturnParts[0];
        semir::ValueId pointer =
            part.Offset == 0 ? memory : gep(memory, part.Offset);
        store(call.second, pointer);
      } else {
        for (size_t index = 0; index != returnAbi.ReturnParts.size(); ++index) {
          const CAbiPart &part = returnAbi.ReturnParts[index];
          semir::ValueId value =
              addInstruction(semir::Opcode::ExtractValue, part.Type,
                             {call.second}, static_cast<uint32_t>(index))
                  .second;
          semir::ValueId pointer =
              part.Offset == 0 ? memory : gep(memory, part.Offset);
          store(value, pointer);
        }
      }
      semir::ValueId result = load(returnAbi.LogicalType, memory);
      addInstruction(semir::Opcode::Ret, Module.VoidType, {result});
    }
  } else if (Module.Types.get(returnAbi.LogicalType).Kind ==
             semir::TypeKind::Void) {
    addInstruction(semir::Opcode::Ret, Module.VoidType, {});
  } else {
    addInstruction(semir::Opcode::Ret, Module.VoidType, {call.second});
  }
  FunctionNames[sourceName] = wrapperId;
}

void Sema::Impl::importCRecord(CXCursor cursor, llvm::StringRef nameSpace) {
  CXType type = clang_getCursorType(cursor);
  CXString spelling = clang_getTypeSpelling(type);
  std::string key = CRecordNamespace + ":" + clang_getCString(spelling);
  clang_disposeString(spelling);
  std::string name = [&] {
    CXString value = clang_getCursorSpelling(cursor);
    std::string result = clang_getCString(value);
    clang_disposeString(value);
    return result;
  }();
  if (name.empty())
    return;
  auto existing = CRecordTypes.find(key);
  semir::TypeId named;
  if (existing == CRecordTypes.end()) {
    std::string qualifiedName = nameSpace.str() + "." + name;
    semir::NameId qualified = Module.Names.add(qualifiedName);
    named = Module.Types.addNamedStruct(qualified);
    CRecordTypes[key] = named;
  } else {
    named = existing->second;
  }
  NamedTypes[nameSpace.str() + "." + name] = named;
  if (!clang_isCursorDefinition(cursor)) {
    if (existing == CRecordTypes.end())
      Module.Types.setStructOpaque(named, true);
    return;
  }
  if (FilledCRecordTypes.contains(named.getRawEncoding()))
    return;
  FilledCRecordTypes.insert(named.getRawEncoding());

  bool isUnion = clang_getCursorKind(cursor) == CXCursor_UnionDecl;
  bool hasBitField = false;
  llvm::SmallVector<semir::TypeId, 0> fields;
  struct FieldContext {
    Sema::Impl *Self;
    llvm::SmallVector<semir::TypeId, 0> *Fields;
    bool *HasBitField;
  } fieldContext{this, &fields, &hasBitField};
  auto fieldVisitor = [](CXCursor field, CXClientData data) {
    FieldContext &context = *static_cast<FieldContext *>(data);
    if (clang_Cursor_isBitField(field))
      *context.HasBitField = true;
    context.Fields->push_back(
        context.Self->convertCType(clang_getCursorType(field)));
    return CXVisit_Continue;
  };
  clang_Type_visitFields(type, fieldVisitor, &fieldContext);
  long long size = clang_Type_getSizeOf(type);
  if (isUnion || hasBitField || fields.empty() || size <= 0) {
    semir::TypeId byte = Module.Types.addInteger(8);
    fields.clear();
    fields.push_back(Module.Types.addArray(
        byte, size > 0 ? static_cast<uint64_t>(size) : 1));
  }
  Module.Types.setStructBody(named, fields, false);
  Module.Types.setStructOpaque(named, false);
}

void Sema::Impl::importCEnum(CXCursor cursor, llvm::StringRef nameSpace) {
  semir::TypeId type = Module.Types.addInteger(32);
  CXString spelling = clang_getTypeSpelling(clang_getCursorType(cursor));
  std::string key = CRecordNamespace + ":" + clang_getCString(spelling);
  clang_disposeString(spelling);
  CRecordTypes[key] = type;
  CXString nameValue = clang_getCursorSpelling(cursor);
  std::string name = clang_getCString(nameValue);
  clang_disposeString(nameValue);
  if (!name.empty())
    NamedTypes[nameSpace.str() + "." + name] = type;

  struct Context {
    Sema::Impl *Self;
    llvm::StringRef NameSpace;
    semir::TypeId Type;
  } context{this, nameSpace, type};
  auto visitor = [](CXCursor constant, CXCursor, CXClientData data) {
    Context &context = *static_cast<Context *>(data);
    if (clang_getCursorKind(constant) != CXCursor_EnumConstantDecl)
      return CXChildVisit_Continue;
    CXString spelling = clang_getCursorSpelling(constant);
    std::string name = clang_getCString(spelling);
    clang_disposeString(spelling);
    if (name.empty())
      return CXChildVisit_Continue;
    int64_t value = clang_getEnumConstantDeclValue(constant);
    semir::ConstantId id = context.Self->Module.Constants.addInteger(
        context.Type, llvm::APInt(32, static_cast<uint64_t>(value), true));
    context.Self->ConstValues[context.NameSpace.str() + "." + name] = {
        context.Type, id};
    return CXChildVisit_Continue;
  };
  clang_visitChildren(cursor, visitor, &context);
}

void Sema::Impl::importCTypedef(CXCursor cursor, llvm::StringRef nameSpace) {
  CXString nameValue = clang_getCursorSpelling(cursor);
  std::string name = clang_getCString(nameValue);
  clang_disposeString(nameValue);
  if (name.empty())
    return;
  CXType underlying = clang_getTypedefDeclUnderlyingType(cursor);
  semir::TypeId type = convertCType(underlying);
  NamedTypes[nameSpace.str() + "." + name] = type;
  CXString spelling = clang_getTypeSpelling(clang_getCursorType(cursor));
  CRecordTypes[CRecordNamespace + ":" + clang_getCString(spelling)] = type;
  clang_disposeString(spelling);
}

void Sema::Impl::importCVar(CXCursor cursor, llvm::StringRef nameSpace) {
  if (!clang_Cursor_hasVarDeclGlobalStorage(cursor))
    return;
  CXLinkageKind linkage = clang_getCursorLinkage(cursor);
  if (linkage == CXLinkage_Internal || linkage == CXLinkage_NoLinkage)
    return;
  CXString nameValue = clang_getCursorSpelling(cursor);
  std::string name = clang_getCString(nameValue);
  clang_disposeString(nameValue);
  if (name.empty())
    return;
  std::string qualified = nameSpace.str() + "." + name;
  if (GlobalNames.count(qualified))
    return;
  CXType type = clang_getCursorType(cursor);
  semir::Global global;
  global.Name = Module.Names.add(name);
  global.Type = convertCType(type);
  global.Link = semir::Linkage::External;
  global.IsDeclaration = true;
  global.IsConstant = clang_isConstQualifiedType(type) != 0;
  semir::GlobalId id(static_cast<uint32_t>(Module.Globals.size()));
  Module.Globals.push_back(global);
  GlobalNames[qualified] = id;
}

void Sema::Impl::importCMacro(CXTranslationUnit unit, CXCursor cursor,
                              llvm::StringRef nameSpace) {
  if (clang_Cursor_isMacroFunctionLike(cursor))
    return;
  CXString nameValue = clang_getCursorSpelling(cursor);
  std::string name = clang_getCString(nameValue);
  clang_disposeString(nameValue);
  if (name.empty())
    return;
  std::string qualified = nameSpace.str() + "." + name;
  if (ConstValues.count(qualified))
    return;
  CXSourceRange range = clang_getCursorExtent(cursor);
  CXToken *tokens = nullptr;
  unsigned count = 0;
  clang_tokenize(unit, range, &tokens, &count);
  if (!tokens || count < 2) {
    if (tokens)
      clang_disposeTokens(unit, tokens, count);
    return;
  }
  llvm::SmallVector<std::string, 8> spellings;
  for (unsigned i = 1; i < count; ++i) {
    CXString spelling = clang_getTokenSpelling(unit, tokens[i]);
    spellings.push_back(clang_getCString(spelling));
    clang_disposeString(spelling);
  }
  clang_disposeTokens(unit, tokens, count);

  if (spellings.size() == 1 &&
      llvm::StringRef(spellings[0]).starts_with("\"")) {
    std::string bytes = decodeCStringLiteral(spellings[0]);
    bytes.push_back('\0');
    semir::TypeId byte = Module.Types.addInteger(8);
    semir::TypeId type = Module.Types.addArray(byte, bytes.size());
    semir::ConstantId value = Module.Constants.addString(type, bytes);
    ConstValues[qualified] = ConstValue{type, value};
    return;
  }

  size_t position = 0;
  std::function<std::optional<int64_t>()> parseExpression;
  std::function<std::optional<int64_t>()> parsePrimary;
  std::function<std::optional<int64_t>()> parseUnary;
  parsePrimary = [&]() -> std::optional<int64_t> {
    if (position >= spellings.size())
      return std::nullopt;
    const std::string &text = spellings[position];
    if (text == "(") {
      ++position;
      auto value = parseExpression();
      if (!value || position >= spellings.size() || spellings[position] != ")")
        return std::nullopt;
      ++position;
      return value;
    }
    if (llvm::StringRef(text).starts_with("'") &&
        llvm::StringRef(text).ends_with("'")) {
      ++position;
      std::string decoded = decodeCStringLiteral(text);
      if (decoded.empty())
        return std::nullopt;
      return static_cast<int64_t>(static_cast<unsigned char>(decoded.front()));
    }
    bool identifierStart = (text[0] >= 'a' && text[0] <= 'z') ||
                           (text[0] >= 'A' && text[0] <= 'Z') || text[0] == '_';
    if (identifierStart) {
      auto it = CMacroIntegers.find(text);
      if (it == CMacroIntegers.end())
        return std::nullopt;
      ++position;
      return it->second;
    }
    std::string number = text;
    while (!number.empty() && (number.back() == 'u' || number.back() == 'U' ||
                               number.back() == 'l' || number.back() == 'L'))
      number.pop_back();
    uint64_t value = 0;
    if (number.empty() || llvm::StringRef(number).getAsInteger(0, value))
      return std::nullopt;
    ++position;
    return static_cast<int64_t>(value);
  };
  parseUnary = [&]() -> std::optional<int64_t> {
    if (position < spellings.size()) {
      const std::string &text = spellings[position];
      if (text == "-" || text == "+" || text == "~" || text == "!") {
        ++position;
        auto value = parseUnary();
        if (!value)
          return std::nullopt;
        if (text == "-")
          return -*value;
        if (text == "+")
          return *value;
        if (text == "~")
          return ~*value;
        return *value == 0 ? 1 : 0;
      }
    }
    return parsePrimary();
  };
  std::function<std::optional<int64_t>(int)> binary;
  binary = [&](int minPrecedence) -> std::optional<int64_t> {
    auto lhs = parseUnary();
    if (!lhs)
      return std::nullopt;
    while (position < spellings.size()) {
      const std::string &op = spellings[position];
      int precedence = 0;
      if (op == "*" || op == "/" || op == "%")
        precedence = 5;
      else if (op == "+" || op == "-")
        precedence = 4;
      else if (op == "<<" || op == ">>")
        precedence = 3;
      else if (op == "&")
        precedence = 2;
      else if (op == "^")
        precedence = 1;
      else if (op == "|")
        precedence = 0;
      else
        break;
      if (precedence < minPrecedence)
        break;
      ++position;
      auto rhs = binary(precedence + 1);
      if (!rhs)
        return std::nullopt;
      if (op == "*")
        *lhs *= *rhs;
      else if (op == "/") {
        if (*rhs == 0)
          return std::nullopt;
        *lhs /= *rhs;
      } else if (op == "%") {
        if (*rhs == 0)
          return std::nullopt;
        *lhs %= *rhs;
      } else if (op == "+")
        *lhs += *rhs;
      else if (op == "-")
        *lhs -= *rhs;
      else if (op == "<<")
        *lhs <<= *rhs;
      else if (op == ">>")
        *lhs >>= *rhs;
      else if (op == "&")
        *lhs &= *rhs;
      else if (op == "^")
        *lhs ^= *rhs;
      else if (op == "|")
        *lhs |= *rhs;
    }
    return lhs;
  };
  parseExpression = [&]() -> std::optional<int64_t> { return binary(0); };
  auto value = parseExpression();
  if (!value || position != spellings.size())
    return;
  CMacroIntegers[name] = *value;
  semir::TypeId type = Module.Types.addInteger(
      *value >= -2147483648LL && *value <= 2147483647LL ? 32 : 64);
  semir::ConstantId id = Module.Constants.addInteger(
      type, llvm::APInt(Module.Types.get(type).Data0,
                        static_cast<uint64_t>(*value), true));
  ConstValues[qualified] = ConstValue{type, id};
}

void Sema::Impl::importCDeclarations(CXTranslationUnit unit,
                                     llvm::StringRef nameSpace,
                                     llvm::StringRef headerPath) {
  struct Context {
    Sema::Impl *Self;
    CXTranslationUnit Unit;
    llvm::StringRef NameSpace;
    llvm::StringRef Header;
  } context{this, unit, nameSpace, headerPath};
  auto visitor = [](CXCursor cursor, CXCursor, CXClientData data) {
    Context &context = *static_cast<Context *>(data);
    switch (clang_getCursorKind(cursor)) {
    case CXCursor_StructDecl:
    case CXCursor_UnionDecl:
      context.Self->importCRecord(cursor, context.NameSpace);
      break;
    case CXCursor_EnumDecl:
      context.Self->importCEnum(cursor, context.NameSpace);
      break;
    case CXCursor_TypedefDecl:
      context.Self->importCTypedef(cursor, context.NameSpace);
      break;
    case CXCursor_VarDecl:
      context.Self->importCVar(cursor, context.NameSpace);
      break;
    case CXCursor_MacroDefinition:
      context.Self->importCMacro(context.Unit, cursor, context.NameSpace);
      break;
    default:
      break;
    }
    return CXChildVisit_Continue;
  };
  clang_visitChildren(clang_getTranslationUnitCursor(unit), visitor, &context);
}

void Sema::Impl::importCHeader(llvm::StringRef header,
                               llvm::StringRef nameSpace) {
  llvm::SmallString<256> headerPath(header);
  if (!llvm::sys::path::is_absolute(headerPath)) {
    bool found = false;
    llvm::SmallVector<llvm::StringRef, 16> directories;
    directories.push_back(Options.SourceDirectory);
    for (const std::string &path : Options.CIncludePaths)
      directories.push_back(path);
    for (const std::string &path : Options.CSystemIncludePaths)
      directories.push_back(path);
    directories.push_back("/usr/local/include");
    directories.push_back("/usr/include/x86_64-linux-gnu");
    directories.push_back("/usr/include");
    for (llvm::StringRef directory : directories) {
      if (directory.empty())
        continue;
      llvm::SmallString<256> candidate(directory);
      llvm::sys::path::append(candidate, header);
      if (llvm::sys::fs::exists(candidate)) {
        headerPath = candidate;
        found = true;
        break;
      }
    }
    if (!found)
      headerPath = header;
  }

  CXIndex index = clang_createIndex(0, 0);
  llvm::SmallVector<std::string, 8> argumentStorage;
  argumentStorage.push_back("-x");
  argumentStorage.push_back("c-header");
  std::string targetTriple = Options.TargetTriple;
  if (targetTriple.empty())
    targetTriple = llvm::sys::getDefaultTargetTriple();
  argumentStorage.push_back("-target");
  argumentStorage.push_back(targetTriple);
  for (const std::string &path : Options.CIncludePaths)
    argumentStorage.push_back("-I" + path);
  for (const std::string &path : Options.CSystemIncludePaths)
    argumentStorage.push_back("-isystem" + path);
  argumentStorage.push_back("-isystem/usr/local/include");
  argumentStorage.push_back("-isystem/usr/include/x86_64-linux-gnu");
  argumentStorage.push_back("-isystem/usr/include");
  for (const std::string &define : Options.CDefines)
    argumentStorage.push_back("-D" + define);
  if (!Options.CStandard.empty())
    argumentStorage.push_back("-std=" + Options.CStandard);
  llvm::SmallVector<const char *, 16> arguments;
  for (const std::string &argument : argumentStorage)
    arguments.push_back(argument.c_str());

  uint64_t cacheKey = 1469598103934665603ull;
  auto mix = [&](llvm::StringRef value) {
    cacheKey ^= value.size();
    cacheKey *= 1099511628211ull;
    for (char c : value) {
      cacheKey ^= static_cast<unsigned char>(c);
      cacheKey *= 1099511628211ull;
    }
  };
  mix("pllvm.importC.v2");
  mix(pllvm::version());
  {
    CXString version = clang_getClangVersion();
    mix(clang_getCString(version));
    clang_disposeString(version);
  }
  mix(headerPath);
  auto headerBuffer = llvm::MemoryBuffer::getFile(headerPath);
  if (headerBuffer)
    mix((*headerBuffer)->getBuffer());
  for (const std::string &argument : argumentStorage)
    mix(argument);

  llvm::SmallString<256> cachePath;
  if (!Options.CCacheDir.empty()) {
    cachePath = Options.CCacheDir;
    llvm::sys::path::append(cachePath, "importC");
    llvm::sys::fs::create_directories(cachePath);
    llvm::sys::path::append(cachePath, llvm::utohexstr(cacheKey) + ".pch");
  }

  CXTranslationUnit unit = nullptr;
  bool cacheHit = false;
  if (!cachePath.empty() && llvm::sys::fs::exists(cachePath)) {
    unit = clang_createTranslationUnit(index, cachePath.c_str());
    if (unit) {
      cacheHit = true;
      if (Options.Verbose)
        llvm::errs() << "pllvm: importC cache hit for '" << header << "'\n";
    }
  }
  if (!unit) {
    unit = clang_parseTranslationUnit(
        index, headerPath.c_str(), arguments.data(),
        static_cast<int>(arguments.size()), nullptr, 0,
        CXTranslationUnit_DetailedPreprocessingRecord);
    if (Options.Verbose && !cachePath.empty())
      llvm::errs() << "pllvm: importC cache miss for '" << header << "'\n";
  }
  if (!unit) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot parse C header '" + header.str() + "'"});
    clang_disposeIndex(index);
    return;
  }

  CRecordNamespace = nameSpace.str();
  importCDeclarations(unit, nameSpace, headerPath);

  struct ImportContext {
    Sema::Impl *Self;
    llvm::StringRef NameSpace;
  } context{this, nameSpace};

  auto visitor = [](CXCursor cursor, CXCursor, CXClientData data) {
    ImportContext &context = *static_cast<ImportContext *>(data);
    if (clang_getCursorKind(cursor) != CXCursor_FunctionDecl)
      return CXChildVisit_Continue;
    CXLinkageKind linkage = clang_getCursorLinkage(cursor);
    if (linkage == CXLinkage_Internal || linkage == CXLinkage_NoLinkage)
      return CXChildVisit_Continue;
    CXString name = clang_getCursorSpelling(cursor);
    std::string functionName = clang_getCString(name);
    clang_disposeString(name);
    if (functionName.empty())
      return CXChildVisit_Continue;

    CXType functionType = clang_getCursorType(cursor);
    int argumentCount = clang_getNumArgTypes(functionType);
    bool varArg = clang_isFunctionTypeVariadic(functionType) != 0;
    CAbiInfo returnAbi = context.Self->classifyCAggregate(
        clang_getResultType(functionType), true);
    llvm::SmallVector<CAbiInfo, 0> parameterAbi;
    llvm::SmallVector<semir::TypeId, 0> logicalParams;
    bool aggregate = returnAbi.Aggregate;
    bool supported = returnAbi.Supported;
    for (int i = 0; i < argumentCount; ++i) {
      CAbiInfo info = context.Self->classifyCAggregate(
          clang_getArgType(functionType, i), false);
      aggregate |= info.Aggregate;
      supported &= info.Supported;
      logicalParams.push_back(info.LogicalType);
      parameterAbi.push_back(info);
    }
    if (!supported || (aggregate && varArg)) {
      context.Self->Diagnostics.report(
          DiagnosticID::warn_unused, SourceLocation(),
          {"skipping C function '" + functionName +
           "': unsupported or variadic aggregate ABI"});
      return CXChildVisit_Continue;
    }
    std::string sourceName = functionName;
    if (context.Self->FunctionNames.count(functionName))
      return CXChildVisit_Continue;

    llvm::SmallVector<semir::TypeId, 0> abiParams;
    if (returnAbi.SRet)
      abiParams.push_back(
          context.Self->Module.Types.addPointer(returnAbi.LogicalType, 0));
    for (const CAbiInfo &info : parameterAbi) {
      if (!info.Aggregate)
        abiParams.push_back(info.LogicalType);
      else if (info.ByVal)
        abiParams.push_back(
            context.Self->Module.Types.addPointer(info.LogicalType, 0));
      else
        for (const CAbiPart &part : info.ParamParts)
          abiParams.push_back(part.Type);
    }
    semir::TypeId abiReturn =
        returnAbi.Aggregate ? returnAbi.AbiReturn : returnAbi.LogicalType;
    semir::TypeId realType =
        context.Self->Module.Types.addFunction(abiReturn, abiParams, varArg);

    semir::Function real;
    real.Name = context.Self->Module.Names.add(functionName);
    real.Type = realType;
    real.IsDeclaration = true;
    real.IsExternal = true;
    semir::FunctionId realId(
        static_cast<uint32_t>(context.Self->Module.Functions.size()));
    context.Self->Module.Functions.push_back(real);
    semir::Function &storedReal =
        context.Self->Module.Functions[realId.getRawEncoding()];
    storedReal.ParamAttributes.resize(abiParams.size());
    size_t abiIndex = 0;
    auto addAttr = [&](size_t index, semir::Attribute attribute) {
      if (index < storedReal.ParamAttributes.size())
        storedReal.ParamAttributes[index].push_back(
            context.Self->Module.Attributes.add(attribute));
    };
    if (returnAbi.SRet) {
      semir::Attribute sret;
      sret.Kind = semir::AttributeKind::Type;
      sret.Name = context.Self->Module.Names.add("sret");
      sret.Type = returnAbi.LogicalType;
      addAttr(abiIndex, sret);
      semir::Attribute align;
      align.Kind = semir::AttributeKind::Integer;
      align.Name = context.Self->Module.Names.add("align");
      align.Value = returnAbi.Align;
      addAttr(abiIndex, align);
      ++abiIndex;
    }
    for (size_t i = 0; i != parameterAbi.size(); ++i) {
      const CAbiInfo &info = parameterAbi[i];
      if (info.Aggregate && info.ByVal) {
        semir::Attribute byval;
        byval.Kind = semir::AttributeKind::Type;
        byval.Name = context.Self->Module.Names.add("byval");
        byval.Type = info.LogicalType;
        addAttr(abiIndex, byval);
        semir::Attribute align;
        align.Kind = semir::AttributeKind::Integer;
        align.Name = context.Self->Module.Names.add("align");
        align.Value = info.Align;
        addAttr(abiIndex, align);
      }
      if (info.AlignStack) {
        semir::Attribute alignStack;
        alignStack.Kind = semir::AttributeKind::Integer;
        alignStack.Name = context.Self->Module.Names.add("alignstack");
        alignStack.Value = 8;
        addAttr(abiIndex, alignStack);
      }
      if (info.Aggregate && !info.ByVal)
        abiIndex += info.ParamParts.size();
      else
        ++abiIndex;
    }

    if (!returnAbi.Aggregate) {
      semir::AttributeId extension =
          context.Self->makeCImportExtensionAttribute(
              clang_getResultType(functionType), false);
      if (extension.isValid())
        storedReal.ReturnAttributes.push_back(extension);
    }
    size_t extensionIndex = returnAbi.SRet ? 1 : 0;
    for (int i = 0; i != argumentCount; ++i) {
      const CAbiInfo &info = parameterAbi[i];
      if (!info.Aggregate) {
        semir::AttributeId extension =
            context.Self->makeCImportExtensionAttribute(
                clang_getArgType(functionType, i), true);
        if (extension.isValid() &&
            extensionIndex < storedReal.ParamAttributes.size())
          storedReal.ParamAttributes[extensionIndex].push_back(extension);
        ++extensionIndex;
      } else if (info.ByVal) {
        ++extensionIndex;
      } else {
        extensionIndex += info.ParamParts.size();
      }
    }
    context.Self->applyDefaultAttributes(storedReal);
    semir::FunctionId exposed = realId;
    if (aggregate)
      context.Self->createCAbiWrapper(realId, realType, logicalParams,
                                      parameterAbi, returnAbi, sourceName);
    if (aggregate) {
      exposed = context.Self->FunctionNames[sourceName];
    } else {
      context.Self->FunctionNames[sourceName] = realId;
    }
    if (!context.NameSpace.empty())
      context.Self
          ->FunctionNames[(context.NameSpace + "." + sourceName).str()] =
          exposed;
    return CXChildVisit_Continue;
  };

  clang_visitChildren(clang_getTranslationUnitCursor(unit), visitor, &context);
  CRecordNamespace.clear();
  bool hadError = false;
  unsigned diagnostics = clang_getNumDiagnostics(unit);
  for (unsigned i = 0; i < diagnostics; ++i) {
    CXDiagnostic diagnostic = clang_getDiagnostic(unit, i);
    if (clang_getDiagnosticSeverity(diagnostic) >= CXDiagnostic_Error) {
      hadError = true;
      CXString message = clang_getDiagnosticSpelling(diagnostic);
      Diagnostics.report(
          DiagnosticID::err_c_abi, SourceLocation(),
          {std::string("C header: ") + clang_getCString(message)});
      clang_disposeString(message);
    }
    clang_disposeDiagnostic(diagnostic);
  }
  if (!cacheHit && !hadError && !cachePath.empty()) {
    int saved = clang_saveTranslationUnit(unit, cachePath.c_str(),
                                          clang_defaultSaveOptions(unit));
    if (saved != CXError_Success && Options.Verbose)
      llvm::errs() << "pllvm: cannot write importC cache for '" << header
                   << "'\n";
  }
  clang_disposeTranslationUnit(unit);
  clang_disposeIndex(index);
}

void Sema::Impl::parseConst(NodeId node) {
  Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(node),
                Parsed.Tree.getEndTokenIndex(node));
  if (!cursor.consumeKeyword("const"))
    return;
  if (!cursor.at(TokenKind::MetaName)) {
    error(DiagnosticID::err_expected_token, cursor.getIndex(),
          {"meta name", cursor.spelling().str()});
    return;
  }
  std::string name = stripSigil(cursor.spelling());
  TokenIndex nameIndex = cursor.getIndex();
  cursor.advance();
  if (!expect(cursor, TokenKind::Equal, "="))
    return;
  semir::TypeId type = parseType(cursor);
  if (cursor.atEnd()) {
    error(DiagnosticID::err_expected_constant, cursor.getIndex());
    return;
  }

  semir::ConstantId value;
  const semir::Type &typeRecord = Module.Types.get(type);
  if (cursor.at(TokenKind::GlobalName) &&
      cursor.peek(1).Kind == TokenKind::LParen) {
    std::string functionName = stripSigil(cursor.spelling());
    TokenIndex callLocation = cursor.getIndex();
    const meta::MetaFunction *helper = meta::findMetaFunction(functionName);
    std::optional<llvm::APInt> result;
    if (helper && helper->Return == meta::MetaReturnKind::Integer) {
      cursor.advance();
      cursor.consume(TokenKind::LParen);
      semir::TypeId argument = parseType(cursor);
      cursor.consume(TokenKind::RParen);
      uint64_t number = 0;
      if (functionName == "pllvm.meta.type_size")
        number = getTypeSize(argument);
      else if (functionName == "pllvm.meta.type_align")
        number = getTypeAlign(argument);
      else
        helper = nullptr;
      if (helper)
        result = llvm::APInt(64, number);
    } else {
      cursor.advance(2);
      cursor.consume(TokenKind::RParen);
      result = evaluateMetaFunction(functionName, callLocation);
    }
    if (!result) {
      error(DiagnosticID::err_meta_type, callLocation,
            {"cannot evaluate meta function '" + functionName + "'"});
      value = Module.Constants.addSimple(semir::ConstantKind::Undef, type);
    } else {
      unsigned bits =
          typeRecord.Kind == semir::TypeKind::Integer ? typeRecord.Data0 : 64;
      value = Module.Constants.addInteger(type, result->sextOrTrunc(bits));
    }
    ConstValues[name] = ConstValue{type, value};
    Module.ExportedConstants.push_back({Module.Names.add(name), type, value});
    return;
  }
  if (typeRecord.Kind == semir::TypeKind::Integer) {
    llvm::APInt result = parseMetaIntExpr(cursor, 1024);
    unsigned bits = typeRecord.Data0;
    if (result.getActiveBits() > bits) {
      llvm::SmallString<32> text;
      result.toString(text, 10, false);
      error(DiagnosticID::err_integer_range, nameIndex,
            {text.str().str(), std::to_string(bits)});
      result = result.trunc(bits);
    } else {
      result = result.sextOrTrunc(bits);
    }
    value = Module.Constants.addInteger(type, result);
  } else if (typeRecord.Kind == semir::TypeKind::Float) {
    value = parseConstant(type, cursor);
  } else if (typeRecord.Kind == semir::TypeKind::TargetExt &&
             Module.Names.get(semir::NameId(typeRecord.Data0)) == "str") {
    value = parseConstant(type, cursor);
  } else {
    value = parseConstant(type, cursor);
  }

  if (ConstValues.count(name)) {
    error(DiagnosticID::err_duplicate_definition, nameIndex, {name});
    return;
  }
  ConstValues[name] = ConstValue{type, value};
  Module.ExportedConstants.push_back({Module.Names.add(name), type, value});
}

llvm::APInt Sema::Impl::parseMetaIntExpr(Cursor &cursor, unsigned width,
                                         unsigned minPrecedence) {
  auto parsePrimary = [&]() -> llvm::APInt {
    if (cursor.at(TokenKind::LParen)) {
      cursor.advance();
      llvm::APInt value = parseMetaIntExpr(cursor, width, 0);
      expect(cursor, TokenKind::RParen, ")");
      return value;
    }
    if (cursor.at(TokenKind::Minus) || cursor.at(TokenKind::Plus) ||
        cursor.at(TokenKind::Tilde)) {
      bool negative = cursor.at(TokenKind::Minus);
      bool complement = cursor.at(TokenKind::Tilde);
      cursor.advance();
      llvm::APInt value = parseMetaIntExpr(cursor, width, 12);
      if (negative)
        return -value;
      if (complement)
        return ~value;
      return value;
    }
    if (cursor.at(TokenKind::MetaName)) {
      std::string name = stripSigil(cursor.spelling());
      cursor.advance();
      auto it = ConstValues.find(name);
      if (it == ConstValues.end()) {
        error(DiagnosticID::err_unknown_symbol, cursor.getIndex(), {name});
        return llvm::APInt(width, 0);
      }
      const semir::Constant &constant = Module.Constants.get(it->second.Value);
      if (constant.Kind != semir::ConstantKind::Integer) {
        error(DiagnosticID::err_constant, cursor.getIndex(),
              {"constant is not an integer"});
        return llvm::APInt(width, 0);
      }
      return Module.Constants.getInteger(it->second.Value).sextOrTrunc(width);
    }
    if (cursor.at(TokenKind::Integer)) {
      llvm::StringRef text = cursor.spelling();
      cursor.advance();
      bool negative = false;
      if (text.starts_with("-")) {
        negative = true;
        text = text.drop_front();
      }
      unsigned radix = 10;
      if (text.starts_with("0x") || text.starts_with("0X")) {
        text = text.drop_front(2);
        radix = 16;
      }
      llvm::APInt value(width, text, radix);
      return negative ? -value : value;
    }
    error(DiagnosticID::err_expected_constant, cursor.getIndex());
    cursor.advance();
    return llvm::APInt(width, 0);
  };

  llvm::APInt lhs = parsePrimary();
  while (true) {
    llvm::StringRef op;
    unsigned precedence = 0;
    if (cursor.at(TokenKind::Pipe)) {
      op = "|";
      precedence = 1;
    } else if (cursor.at(TokenKind::Caret)) {
      op = "^";
      precedence = 2;
    } else if (cursor.at(TokenKind::Ampersand)) {
      op = "&";
      precedence = 3;
    } else if (cursor.at(TokenKind::LessLess) ||
               cursor.at(TokenKind::GreaterGreater)) {
      op = cursor.spelling();
      precedence = 4;
    } else if (cursor.at(TokenKind::Plus) || cursor.at(TokenKind::Minus)) {
      op = cursor.spelling();
      precedence = 5;
    } else if (cursor.at(TokenKind::Star) || cursor.at(TokenKind::Slash) ||
               cursor.at(TokenKind::Percent)) {
      op = cursor.spelling();
      precedence = 6;
    } else {
      break;
    }
    if (precedence < minPrecedence)
      break;
    cursor.advance();
    llvm::APInt rhs = parseMetaIntExpr(cursor, width, precedence + 1);
    if (op == "|")
      lhs = lhs | rhs;
    else if (op == "^")
      lhs = lhs ^ rhs;
    else if (op == "&")
      lhs = lhs & rhs;
    else if (op == "<<")
      lhs = lhs << rhs.getLimitedValue(width);
    else if (op == ">>")
      lhs = lhs.lshr(rhs.getLimitedValue(width));
    else if (op == "+")
      lhs = lhs + rhs;
    else if (op == "-")
      lhs = lhs - rhs;
    else if (op == "*")
      lhs = lhs * rhs;
    else if (op == "/") {
      if (rhs.isZero()) {
        error(DiagnosticID::err_division_by_zero, cursor.getIndex());
        lhs = llvm::APInt(width, 0);
      } else {
        lhs = lhs.udiv(rhs);
      }
    } else if (op == "%") {
      if (rhs.isZero()) {
        error(DiagnosticID::err_division_by_zero, cursor.getIndex());
        lhs = llvm::APInt(width, 0);
      } else {
        lhs = lhs.urem(rhs);
      }
    }
  }
  return lhs;
}

uint64_t Sema::Impl::getTypeAlign(semir::TypeId type) const {
  const semir::Type &record = Module.Types.get(type);
  switch (record.Kind) {
  case semir::TypeKind::Integer: {
    uint64_t bytes = (record.Data0 + 7) / 8;
    uint64_t align = 1;
    while (align < bytes && align < 16)
      align <<= 1;
    return align;
  }
  case semir::TypeKind::Float:
    switch (static_cast<semir::FloatKind>(record.Data0)) {
    case semir::FloatKind::Half:
    case semir::FloatKind::BFloat:
      return 2;
    case semir::FloatKind::Float:
      return 4;
    case semir::FloatKind::Double:
      return 8;
    case semir::FloatKind::X86_FP80:
    case semir::FloatKind::FP128:
    case semir::FloatKind::PPC_FP128:
      return 16;
    }
    return 1;
  case semir::TypeKind::Pointer: {
    std::string triple = Options.TargetTriple;
    if (triple.empty())
      triple = llvm::sys::getDefaultTargetTriple();
    return llvm::Triple(triple).isArch64Bit() ? 8 : 4;
  }
  case semir::TypeKind::Array:
    return getTypeAlign(semir::TypeId(record.Data0));
  case semir::TypeKind::Vector: {
    uint64_t bytes = record.Data1 * getTypeSize(semir::TypeId(record.Data0));
    uint64_t align = 1;
    while (align < bytes && align < 16)
      align <<= 1;
    return align;
  }
  case semir::TypeKind::Struct: {
    if ((record.Flags & 1) != 0)
      return 1;
    uint64_t align = 1;
    for (semir::TypeId field :
         Module.Types.getTypeList(record.Data0, record.Data1))
      align = std::max(align, getTypeAlign(field));
    return align;
  }
  default:
    return 1;
  }
}

uint64_t Sema::Impl::getTypeSize(semir::TypeId type) const {
  const semir::Type &record = Module.Types.get(type);
  switch (record.Kind) {
  case semir::TypeKind::Integer:
    return (record.Data0 + 7) / 8;
  case semir::TypeKind::Float:
    switch (static_cast<semir::FloatKind>(record.Data0)) {
    case semir::FloatKind::Half:
    case semir::FloatKind::BFloat:
      return 2;
    case semir::FloatKind::Float:
      return 4;
    case semir::FloatKind::Double:
      return 8;
    case semir::FloatKind::X86_FP80:
      return 10;
    case semir::FloatKind::FP128:
    case semir::FloatKind::PPC_FP128:
      return 16;
    }
    return 0;
  case semir::TypeKind::Pointer: {
    std::string triple = Options.TargetTriple;
    if (triple.empty())
      triple = llvm::sys::getDefaultTargetTriple();
    return llvm::Triple(triple).isArch64Bit() ? 8 : 4;
  }
  case semir::TypeKind::Array:
    return record.Data1 * getTypeSize(semir::TypeId(record.Data0));
  case semir::TypeKind::Vector:
    return record.Data1 * getTypeSize(semir::TypeId(record.Data0));
  case semir::TypeKind::Struct: {
    bool packed = (record.Flags & 1) != 0;
    uint64_t align = getTypeAlign(type);
    uint64_t size = 0;
    for (semir::TypeId field :
         Module.Types.getTypeList(record.Data0, record.Data1)) {
      uint64_t fieldAlign = packed ? 1 : getTypeAlign(field);
      if (fieldAlign > 1)
        size = (size + fieldAlign - 1) / fieldAlign * fieldAlign;
      size += getTypeSize(field);
    }
    if (!packed && align > 1)
      size = (size + align - 1) / align * align;
    return size;
  }
  default:
    return 0;
  }
}

bool Sema::Impl::evaluateMetaPredicate(llvm::StringRef function, Cursor &cursor,
                                       bool &condition) {
  const meta::MetaFunction *helper = meta::findMetaFunction(function);
  if (!helper)
    return false;
  if (!cursor.consume(TokenKind::LParen))
    return true;
  llvm::SmallVector<semir::TypeId, 2> types;
  llvm::SmallVector<uint64_t, 2> integers;
  for (size_t i = 0; i != helper->Params.size(); ++i) {
    if (i != 0)
      cursor.consume(TokenKind::Comma);
    if (helper->Params[i] == meta::MetaParamKind::Type)
      types.push_back(parseType(cursor));
    else
      integers.push_back(parseMetaIntExpr(cursor, 64).getZExtValue());
  }
  cursor.consume(TokenKind::RParen);

  if (function == "pllvm.meta.size_is")
    condition = getTypeSize(types[0]) == integers[0];
  else if (function == "pllvm.meta.size_le")
    condition = getTypeSize(types[0]) <= integers[0];
  else if (function == "pllvm.meta.size_ge")
    condition = getTypeSize(types[0]) >= integers[0];
  else if (function == "pllvm.meta.align_is")
    condition = getTypeAlign(types[0]) == integers[0];
  else if (function == "pllvm.meta.align_le")
    condition = getTypeAlign(types[0]) <= integers[0];
  else if (function == "pllvm.meta.align_ge")
    condition = getTypeAlign(types[0]) >= integers[0];
  else if (function == "pllvm.meta.type_is_void")
    condition = Module.Types.get(types[0]).Kind == semir::TypeKind::Void;
  else if (function == "pllvm.meta.type_is_integer")
    condition = Module.Types.get(types[0]).Kind == semir::TypeKind::Integer;
  else if (function == "pllvm.meta.type_is_float")
    condition = Module.Types.get(types[0]).Kind == semir::TypeKind::Float;
  else if (function == "pllvm.meta.type_is_pointer")
    condition = Module.Types.get(types[0]).Kind == semir::TypeKind::Pointer;
  else if (function == "pllvm.meta.type_is_array")
    condition = Module.Types.get(types[0]).Kind == semir::TypeKind::Array;
  else if (function == "pllvm.meta.type_is_vector")
    condition = Module.Types.get(types[0]).Kind == semir::TypeKind::Vector;
  else if (function == "pllvm.meta.type_is_struct")
    condition = Module.Types.get(types[0]).Kind == semir::TypeKind::Struct;
  else if (function == "pllvm.meta.type_is_function")
    condition = Module.Types.get(types[0]).Kind == semir::TypeKind::Function;
  else
    condition = false;
  return true;
}

void Sema::Impl::parseStaticAssert(NodeId node) {
  Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(node),
                Parsed.Tree.getEndTokenIndex(node));
  cursor.consumeKeyword("static_assert");
  uint32_t begin = cursor.getIndex().getRawEncoding();
  uint32_t end = cursor.getEnd().getRawEncoding();
  if (cursor.at(TokenKind::GlobalName) &&
      cursor.spelling().starts_with("@pllvm.meta.")) {
    std::string function = stripSigil(cursor.spelling());
    const meta::MetaFunction *helper = meta::findMetaFunction(function);
    if (!helper) {
      error(DiagnosticID::err_unknown_symbol, cursor.getIndex(), {function});
      return;
    }
    if (helper->Return != meta::MetaReturnKind::Bool) {
      error(DiagnosticID::err_meta_type, cursor.getIndex(),
            {"boolean meta predicate", function});
      return;
    }
    cursor.advance();
    bool condition = false;
    evaluateMetaPredicate(function, cursor, condition);
    if (!condition) {
      std::string message;
      while (!cursor.atEnd()) {
        if (cursor.at(TokenKind::Comma)) {
          cursor.advance();
          if (cursor.at(TokenKind::String))
            message = unquote(cursor.spelling());
          break;
        }
        cursor.advance();
      }
      error(DiagnosticID::err_static_assert_failed, node, {message});
    }
    return;
  }
  bool condition = true;
  // Configuration predicates are evaluated from their token spelling first.
  std::string conditionText;
  for (uint32_t i = begin; i <= end; ++i) {
    if (Parsed.Tokens.getToken(TokenIndex(i)).is(TokenKind::Comma))
      break;
    if (!conditionText.empty())
      conditionText += ' ';
    conditionText += Parsed.Tokens.getSpelling(TokenIndex(i)).str();
  }
  if (conditionText.find("cfg") != std::string::npos ||
      conditionText.find("target_") != std::string::npos ||
      conditionText.find("llvm_version") != std::string::npos) {
    condition = ConfigData.evaluate(conditionText);
  } else {
    // Integer comparison over meta constants.
    llvm::APInt lhs = parseMetaIntExpr(cursor, 1024);
    llvm::StringRef op;
    if (cursor.at(TokenKind::EqualEqual)) {
      op = "==";
      cursor.advance();
    } else if (cursor.at(TokenKind::NotEqual)) {
      op = "!=";
      cursor.advance();
    } else if (cursor.at(TokenKind::LessEqual)) {
      op = "<=";
      cursor.advance();
    } else if (cursor.at(TokenKind::GreaterEqual)) {
      op = ">=";
      cursor.advance();
    } else if (cursor.at(TokenKind::Less)) {
      op = "<";
      cursor.advance();
    } else if (cursor.at(TokenKind::Greater)) {
      op = ">";
      cursor.advance();
    }
    if (!op.empty()) {
      llvm::APInt rhs = parseMetaIntExpr(cursor, 1024);
      if (op == "==")
        condition = lhs == rhs;
      else if (op == "!=")
        condition = lhs != rhs;
      else if (op == "<")
        condition = lhs.ult(rhs);
      else if (op == "<=")
        condition = lhs.ule(rhs);
      else if (op == ">")
        condition = lhs.ugt(rhs);
      else
        condition = lhs.uge(rhs);
    }
  }
  if (!condition) {
    std::string message;
    while (!cursor.atEnd()) {
      if (cursor.at(TokenKind::Comma)) {
        cursor.advance();
        if (cursor.at(TokenKind::String))
          message = unquote(cursor.spelling());
        break;
      }
      cursor.advance();
    }
    error(DiagnosticID::err_static_assert_failed, node, {message});
  }
}

void Sema::Impl::parseTemplateDefinition(NodeId node) {
  Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(node),
                Parsed.Tree.getEndTokenIndex(node));
  if (!cursor.consumeKeyword("template") || !cursor.consumeKeyword("define"))
    return;
  TokenIndex returnBegin = cursor.getIndex();
  TokenIndex nameIndex;
  while (!cursor.atEnd() && !cursor.at(TokenKind::GlobalName))
    cursor.advance();
  if (!cursor.at(TokenKind::GlobalName)) {
    error(DiagnosticID::err_expected_global, cursor.getIndex());
    return;
  }
  nameIndex = cursor.getIndex();
  TemplateDef definition;
  definition.Node = node;
  definition.Name = stripSigil(cursor.spelling());
  if (llvm::StringRef(definition.Name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, nameIndex, {definition.Name});
  definition.ReturnBegin = returnBegin;
  definition.ReturnEnd = TokenIndex(nameIndex.getRawEncoding() - 1);
  cursor.advance();

  if (cursor.at(TokenKind::Less)) {
    definition.ParamsBegin = TokenIndex(cursor.getIndex().getRawEncoding() + 1);
    uint32_t begin = cursor.getIndex().getRawEncoding() + 1;
    unsigned depth = 1;
    uint32_t close = begin;
    for (; close <= Parsed.Tree.getEndTokenIndex(node).getRawEncoding();
         ++close) {
      TokenKind kind = Parsed.Tokens.getToken(TokenIndex(close)).Kind;
      if (kind == TokenKind::Less)
        ++depth;
      else if (kind == TokenKind::Greater) {
        if (--depth == 0)
          break;
      }
    }
    definition.ParamsEnd = TokenIndex(close - 1);
    cursor.advanceTo(TokenIndex(close + 1));
  } else {
    definition.ParamsBegin = cursor.getIndex();
    definition.ParamsEnd = cursor.getIndex();
  }

  // Split the template parameter list on top-level commas.
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0> spans;
  if (cursor.getIndex().getRawEncoding() != 0 &&
      definition.ParamsBegin.getRawEncoding() <=
          definition.ParamsEnd.getRawEncoding()) {
    TokenIndex spanBegin = definition.ParamsBegin;
    unsigned depth = 0;
    for (uint32_t i = definition.ParamsBegin.getRawEncoding();
         i <= definition.ParamsEnd.getRawEncoding(); ++i) {
      TokenKind kind = Parsed.Tokens.getToken(TokenIndex(i)).Kind;
      if (kind == TokenKind::LParen || kind == TokenKind::LBracket ||
          kind == TokenKind::Less || kind == TokenKind::LBrace)
        ++depth;
      else if (kind == TokenKind::RParen || kind == TokenKind::RBracket ||
               kind == TokenKind::Greater || kind == TokenKind::RBrace) {
        if (depth != 0)
          --depth;
      } else if (kind == TokenKind::Comma && depth == 0) {
        spans.push_back({spanBegin, TokenIndex(i - 1)});
        spanBegin = TokenIndex(i + 1);
      }
    }
    if (spanBegin.getRawEncoding() <= definition.ParamsEnd.getRawEncoding())
      spans.push_back({spanBegin, definition.ParamsEnd});
  }
  for (auto span : spans) {
    Cursor paramCursor(Parsed.Tokens, span.first, span.second);
    if (paramCursor.atEnd())
      continue;
    TemplateParam param;
    if (paramCursor.at(TokenKind::Identifier) &&
        isTypeKeyword(paramCursor.spelling())) {
      // Value parameter: <type> <name>.
      param.Type = parseType(paramCursor);
      if (paramCursor.at(TokenKind::Identifier)) {
        param.Name = paramCursor.spelling().str();
        paramCursor.advance();
      }
      const semir::Type &record = Module.Types.get(param.Type);
      if (record.Kind == semir::TypeKind::Integer)
        param.ParamKind = TemplateParam::Kind::Integer;
      else if (record.Kind == semir::TypeKind::Float)
        param.ParamKind = TemplateParam::Kind::Float;
      else
        param.ParamKind = TemplateParam::Kind::String;
    } else {
      param.Name = stripSigil(paramCursor.spelling());
      paramCursor.advance();
      if (paramCursor.consume(TokenKind::Colon) && !paramCursor.atEnd()) {
        param.Constraint = paramCursor.spelling().str();
        paramCursor.advance();
      }
      param.ParamKind = TemplateParam::Kind::Type;
    }
    definition.Params.push_back(std::move(param));
  }

  // Skip to the function parameter list, then find the body braces.
  while (!cursor.atEnd() && !cursor.at(TokenKind::LParen))
    cursor.advance();
  if (cursor.at(TokenKind::LParen)) {
    unsigned depth = 0;
    for (uint32_t i = cursor.getIndex().getRawEncoding();
         i <= Parsed.Tree.getEndTokenIndex(node).getRawEncoding(); ++i) {
      TokenKind kind = Parsed.Tokens.getToken(TokenIndex(i)).Kind;
      if (kind == TokenKind::LParen)
        ++depth;
      else if (kind == TokenKind::RParen) {
        if (--depth == 0) {
          cursor.advanceTo(TokenIndex(i + 1));
          break;
        }
      }
    }
  }
  while (!cursor.atEnd() && !cursor.at(TokenKind::LBrace)) {
    if (cursor.atKeyword("fastmath") &&
        cursor.peek(1).Kind == TokenKind::LParen) {
      uint16_t flags = 0;
      parseFastMath(cursor, flags);
      definition.HasFastMathDefaults = true;
      definition.FastMathFlags = flags;
      continue;
    }
    if (cursor.at(TokenKind::AttrGroup) || cursor.at(TokenKind::String) ||
        (cursor.at(TokenKind::Identifier) &&
         isAttributeKeyword(cursor.spelling()))) {
      parseAttributes(cursor, definition.Attributes, true);
      continue;
    }
    cursor.advance();
  }
  if (hasAttribute(node, "target")) {
    semir::Function target;
    parseTargetAttribute(node, target);
    definition.TargetCpu = target.TargetCpu;
    definition.TargetFeatures = target.TargetFeatures;
    definition.TuneCpu = target.TuneCpu;
  }
  if (!cursor.at(TokenKind::LBrace)) {
    error(DiagnosticID::err_expected_token, cursor.getIndex(),
          {"{", cursor.spelling().str()});
    return;
  }
  definition.BodyOpen = cursor.getIndex();
  definition.BodyClose = Parsed.Tree.getEndTokenIndex(node);
  if (Templates.count(definition.Name)) {
    error(DiagnosticID::err_duplicate_definition, nameIndex, {definition.Name});
    return;
  }
  Templates[definition.Name] = std::move(definition);
}

void Sema::Impl::prepareTemplates() {
  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) != NodeKind::MetaTemplate)
      continue;
    if (!isEnabled(item))
      continue;
    parseTemplateDefinition(item);
  }
}

std::string Sema::Impl::typeMangling(semir::TypeId type) const {
  const semir::Type &record = Module.Types.get(type);
  switch (record.Kind) {
  case semir::TypeKind::Void:
    return "v";
  case semir::TypeKind::Integer:
    return "i" + std::to_string(record.Data0);
  case semir::TypeKind::Float:
    switch (static_cast<semir::FloatKind>(record.Data0)) {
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
    return "p" + std::to_string(record.Data1) + "_" +
           typeMangling(semir::TypeId(record.Data0));
  case semir::TypeKind::Array:
    return "a" + std::to_string(record.Data1) + "_" +
           typeMangling(semir::TypeId(record.Data0));
  case semir::TypeKind::Vector:
    return (record.Flags & 1 ? "W" : "w") + std::to_string(record.Data1) + "_" +
           typeMangling(semir::TypeId(record.Data0));
  case semir::TypeKind::Struct: {
    if (semir::NameId(record.Data2).isValid()) {
      llvm::StringRef name = Module.Names.get(semir::NameId(record.Data2));
      return "s" + std::to_string(name.size()) + "_" + name.str();
    }
    std::string result = "t" + std::to_string(record.Data1) + "_";
    for (semir::TypeId field :
         Module.Types.getTypeList(record.Data0, record.Data1)) {
      result += typeMangling(field);
      result += "_";
    }
    return result;
  }
  case semir::TypeKind::Function: {
    std::string result = "F";
    result += typeMangling(semir::TypeId(record.Data0));
    result += "_";
    result += std::to_string(record.Data2);
    result += "_";
    for (semir::TypeId param :
         Module.Types.getTypeList(record.Data1, record.Data2)) {
      result += typeMangling(param);
      result += "_";
    }
    result += (record.Flags & 1) != 0 ? "1" : "0";
    return result;
  }
  case semir::TypeKind::Label:
    return "l";
  case semir::TypeKind::Token:
    return "k";
  case semir::TypeKind::Metadata:
    return "m";
  case semir::TypeKind::TargetExt: {
    llvm::StringRef name = Module.Names.get(semir::NameId(record.Data0));
    return "e" + std::to_string(name.size()) + "_" + name.str();
  }
  }
  return "v";
}

std::string
Sema::Impl::templateMangling(const TemplateDef &definition,
                             llvm::ArrayRef<semir::TypeId> typeArgs,
                             llvm::ArrayRef<semir::ConstantId> valueArgs) {
  std::string module = Options.ModulePath;
  if (module.empty())
    module = "module";
  std::string result = ManglingPrefix.str();
  result += std::to_string(module.size());
  result += module;
  result += "_";
  result += std::to_string(definition.Name.size());
  result += definition.Name;
  result += "_";
  size_t typeIndex = 0;
  size_t valueIndex = 0;
  for (const TemplateParam &param : definition.Params) {
    if (param.ParamKind == TemplateParam::Kind::Type) {
      if (typeIndex < typeArgs.size()) {
        result += "T_";
        result += typeMangling(typeArgs[typeIndex++]);
        result += "_";
      }
    } else if (valueIndex < valueArgs.size()) {
      const semir::Constant &constant =
          Module.Constants.get(valueArgs[valueIndex]);
      if (constant.Kind == semir::ConstantKind::Integer) {
        llvm::SmallString<32> text;
        Module.Constants.getInteger(valueArgs[valueIndex])
            .toString(text, 10, false);
        result += "C";
        result += std::to_string(Module.Types.get(constant.Type).Data0);
        result += "_";
        result += text.str().str();
        result += "_";
      } else if (constant.Kind == semir::ConstantKind::Float) {
        const llvm::APFloat &value =
            Module.Constants.getFloat(valueArgs[valueIndex]);
        llvm::SmallString<40> bits;
        value.bitcastToAPInt().toString(bits, 16, false);
        result += "F";
        result += std::to_string(value.bitcastToAPInt().getBitWidth());
        result += "_";
        result += bits.str().str();
        result += "_";
      } else if (constant.Kind == semir::ConstantKind::String) {
        result += "S";
        result += std::to_string(
            Module.Constants.getString(valueArgs[valueIndex]).size());
        result += "_";
        result += Module.Constants.getString(valueArgs[valueIndex]).str();
        result += "_";
      }
      ++valueIndex;
    }
  }
  return result;
}

semir::FunctionId Sema::Impl::instantiateTemplate(
    const TemplateDef &definition, llvm::ArrayRef<semir::TypeId> typeArgs,
    llvm::ArrayRef<semir::ConstantId> valueArgs, TokenIndex useLocation) {
  if (InstantiationDepth > 256) {
    error(DiagnosticID::err_template_recursion_limit, useLocation, {"256"});
    return {};
  }
  std::string key = templateMangling(definition, typeArgs, valueArgs);
  auto cached = InstantiationCache.find(key);
  if (cached != InstantiationCache.end())
    return cached->second;

  size_t expectedTypes = 0;
  size_t expectedValues = 0;
  for (const TemplateParam &param : definition.Params) {
    if (param.ParamKind == TemplateParam::Kind::Type)
      ++expectedTypes;
    else
      ++expectedValues;
  }
  if (expectedTypes != typeArgs.size() || expectedValues != valueArgs.size()) {
    error(DiagnosticID::err_template_arg_count, useLocation,
          {definition.Name, std::to_string(expectedTypes + expectedValues),
           std::to_string(typeArgs.size() + valueArgs.size())});
    return {};
  }

  size_t typeCheckIndex = 0;
  for (const TemplateParam &param : definition.Params) {
    if (param.ParamKind != TemplateParam::Kind::Type)
      continue;
    semir::TypeId argument = typeArgs[typeCheckIndex++];
    const semir::Type &record = Module.Types.get(argument);
    bool matches = true;
    if (param.Constraint == "integer")
      matches = record.Kind == semir::TypeKind::Integer;
    else if (param.Constraint == "float")
      matches = record.Kind == semir::TypeKind::Float;
    else if (param.Constraint == "ptr")
      matches = record.Kind == semir::TypeKind::Pointer;
    else if (param.Constraint == "numeric")
      matches = record.Kind == semir::TypeKind::Integer ||
                record.Kind == semir::TypeKind::Float;
    else if (param.Constraint == "scalar")
      matches = record.Kind == semir::TypeKind::Integer ||
                record.Kind == semir::TypeKind::Float ||
                record.Kind == semir::TypeKind::Pointer;
    else if (param.Constraint == "vector")
      matches = record.Kind == semir::TypeKind::Vector;
    else if (param.Constraint == "aggregate")
      matches = record.Kind == semir::TypeKind::Array ||
                record.Kind == semir::TypeKind::Struct;
    else if (param.Constraint == "sized")
      matches = record.Kind != semir::TypeKind::Void &&
                record.Kind != semir::TypeKind::Label &&
                record.Kind != semir::TypeKind::Token &&
                record.Kind != semir::TypeKind::Metadata &&
                record.Kind != semir::TypeKind::Function;
    if (!matches) {
      error(DiagnosticID::err_template_constraint, useLocation,
            {typeMangling(argument), param.Constraint});
      return {};
    }
  }

  // Bind template parameters.
  llvm::StringMap<semir::TypeId> savedTypes;
  savedTypes.swap(TypeBindings);
  llvm::StringMap<semir::ConstantId> savedConstants;
  savedConstants.swap(ConstBindings);
  size_t typeIndex = 0;
  size_t valueIndex = 0;
  for (const TemplateParam &param : definition.Params) {
    if (param.ParamKind == TemplateParam::Kind::Type) {
      TypeBindings[param.Name] = typeArgs[typeIndex++];
    } else {
      ConstBindings[param.Name] = valueArgs[valueIndex++];
    }
  }
  ++InstantiationDepth;

  // Parse the return type and parameter list with substitutions active.
  Cursor returnCursor(Parsed.Tokens, definition.ReturnBegin,
                      definition.ReturnEnd);
  semir::TypeId returnType = parseType(returnCursor);
  llvm::SmallVector<semir::TypeId, 0> paramTypes;
  llvm::SmallVector<std::string, 0> paramNames;

  Cursor header(Parsed.Tokens, definition.ReturnEnd, definition.BodyOpen);
  while (!header.atEnd() && !header.at(TokenKind::LParen))
    header.advance();
  if (header.consume(TokenKind::LParen)) {
    while (!header.atEnd() && !header.at(TokenKind::RParen)) {
      if (header.at(TokenKind::Ellipsis)) {
        header.advance();
        break;
      }
      while (!header.atEnd() && isAttributeKeyword(header.spelling()) &&
             !isTypeKeyword(header.spelling()))
        header.advance();
      semir::TypeId paramType = parseType(header);
      std::string paramName;
      if (header.at(TokenKind::LocalName)) {
        paramName = stripSigil(header.spelling());
        header.advance();
      }
      while (!header.atEnd() && isAttributeKeyword(header.spelling()) &&
             !header.at(TokenKind::LocalName) &&
             !isTypeKeyword(header.spelling()))
        header.advance();
      paramTypes.push_back(paramType);
      paramNames.push_back(std::move(paramName));
      if (!header.consume(TokenKind::Comma))
        break;
    }
  }

  std::string mangled = key;
  semir::NameId nameId = Module.Names.add(mangled);
  semir::TypeId functionType =
      Module.Types.addFunction(returnType, paramTypes, false);
  semir::Function function;
  function.Name = nameId;
  function.Type = functionType;
  function.Link = semir::Linkage::LinkOnceODR;
  function.IsDeclaration = false;
  semir::FunctionId functionId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(function);
  // Reserve the slot before parsing the body so recursive references reuse it.
  InstantiationCache[key] = functionId;

  semir::Function &stored = Module.Functions[functionId.getRawEncoding()];
  stored.Attributes.append(definition.Attributes.begin(),
                           definition.Attributes.end());
  stored.HasFastMathDefaults = definition.HasFastMathDefaults;
  stored.FastMathFlags = definition.FastMathFlags;
  stored.TargetCpu = definition.TargetCpu;
  stored.TargetFeatures = definition.TargetFeatures;
  stored.TuneCpu = definition.TuneCpu;
  for (size_t i = 0; i != paramTypes.size(); ++i) {
    semir::ValueId value = Module.Values.add(
        semir::ValueKind::Argument, paramTypes[i], static_cast<uint32_t>(i));
    stored.Params.push_back(value);
    stored.ParamNames.push_back(Module.Names.add(paramNames[i]));
    stored.ParamAttributes.emplace_back();
  }
  applyDefaultAttributes(stored);
  addTargetExtensionAttributes(stored);
  validateTargetSettings(definition.Node, stored);

  llvm::StringMap<semir::ValueId> savedValues;
  savedValues.swap(NamedValues);
  llvm::StringMap<semir::BlockId> savedBlocks;
  savedBlocks.swap(NamedBlocks);
  parseTemplateBody(definition, functionId, paramNames);
  NamedValues.swap(savedValues);
  NamedBlocks.swap(savedBlocks);

  --InstantiationDepth;
  TypeBindings.swap(savedTypes);
  ConstBindings.swap(savedConstants);
  return functionId;
}

void Sema::Impl::parseTemplateBody(const TemplateDef &definition,
                                   semir::FunctionId functionId,
                                   llvm::ArrayRef<std::string> paramNames) {
  semir::Function &function = Module.Functions[functionId.getRawEncoding()];
  NamedValues.clear();
  NamedBlocks.clear();
  FunctionInfo info;
  info.ID = functionId;
  info.Node = definition.Node;
  info.BodyOpen = definition.BodyOpen;
  info.BodyEnd = definition.BodyClose;
  info.HasBody = true;
  info.ParamNames.append(paramNames.begin(), paramNames.end());
  for (size_t i = 0; i != function.Params.size(); ++i)
    if (!info.ParamNames[i].empty())
      NamedValues[info.ParamNames[i]] = function.Params[i];

  // First pass: block labels.
  TokenIndex bodyBegin(definition.BodyOpen.getRawEncoding() + 1);
  for (uint32_t i = bodyBegin.getRawEncoding();
       i < definition.BodyClose.getRawEncoding(); ++i) {
    if ((Parsed.Tokens.getToken(TokenIndex(i)).Kind == TokenKind::Identifier ||
         Parsed.Tokens.getToken(TokenIndex(i)).Kind == TokenKind::String) &&
        Parsed.Tokens.getToken(TokenIndex(i + 1)).Kind == TokenKind::Colon) {
      std::string label = stripSigil(Parsed.Tokens.getSpelling(TokenIndex(i)));
      if (NamedBlocks.count(label))
        continue;
      semir::BlockId block =
          Module.Blocks.add(Module.Names.add(label), functionId);
      function.Blocks.push_back(block);
      NamedBlocks[label] = block;
    }
  }
  if (function.Blocks.empty()) {
    error(DiagnosticID::err_expected_token, definition.Node,
          {"basic block", "template body"});
    return;
  }

  // Second pass: instructions, line-oriented.
  uint32_t i = bodyBegin.getRawEncoding();
  while (i < definition.BodyClose.getRawEncoding()) {
    TokenKind kind = Parsed.Tokens.getToken(TokenIndex(i)).Kind;
    if (kind == TokenKind::Identifier &&
        Parsed.Tokens.getToken(TokenIndex(i + 1)).Kind == TokenKind::Colon) {
      i += 2;
      continue;
    }
    if (kind == TokenKind::RBrace)
      break;
    uint32_t start = i;
    uint32_t startLine =
        SourceManagerRef.getLineCol(Parsed.Tokens.getLocation(TokenIndex(i)))
            .line;
    unsigned depth = 0;
    uint32_t last = i;
    while (i < definition.BodyClose.getRawEncoding()) {
      TokenKind tokenKind = Parsed.Tokens.getToken(TokenIndex(i)).Kind;
      if (tokenKind == TokenKind::RBrace && depth == 0)
        break;
      uint32_t line =
          SourceManagerRef.getLineCol(Parsed.Tokens.getLocation(TokenIndex(i)))
              .line;
      if (depth == 0 && i != start && line > startLine)
        break;
      if (tokenKind == TokenKind::LParen || tokenKind == TokenKind::LBracket ||
          tokenKind == TokenKind::LBrace || tokenKind == TokenKind::Less)
        ++depth;
      else if (tokenKind == TokenKind::RParen ||
               tokenKind == TokenKind::RBracket ||
               tokenKind == TokenKind::RBrace ||
               tokenKind == TokenKind::Greater) {
        if (depth != 0)
          --depth;
      }
      last = i;
      ++i;
    }

    // Find the block containing this instruction by scanning label order.
    std::string currentBlock;
    for (uint32_t j = start;; --j) {
      if ((Parsed.Tokens.getToken(TokenIndex(j)).Kind ==
               TokenKind::Identifier ||
           Parsed.Tokens.getToken(TokenIndex(j)).Kind == TokenKind::String) &&
          Parsed.Tokens.getToken(TokenIndex(j + 1)).Kind == TokenKind::Colon) {
        currentBlock = stripSigil(Parsed.Tokens.getSpelling(TokenIndex(j)));
        break;
      }
      if (j == bodyBegin.getRawEncoding())
        break;
    }
    auto blockIt = NamedBlocks.find(currentBlock);
    if (blockIt == NamedBlocks.end())
      continue;

    NodeKind nodeKind =
        Parsed.Tokens.getSpelling(TokenIndex(start)) == "ret" ||
                Parsed.Tokens.getSpelling(TokenIndex(start)) == "br" ||
                Parsed.Tokens.getSpelling(TokenIndex(start)) == "switch" ||
                Parsed.Tokens.getSpelling(TokenIndex(start)) == "unreachable"
            ? NodeKind::Terminator
            : NodeKind::Instruction;
    if (Parsed.Tokens.getSpelling(TokenIndex(start)) == "static_assert") {
      NodeId node = Parsed.Tree.addNode(
          NodeKind::MetaStaticAssert, TokenIndex(start), TokenIndex(last),
          static_cast<uint32_t>(Parsed.Tree.size()));
      parseStaticAssert(node);
      continue;
    }
    if (Parsed.Tokens.getSpelling(TokenIndex(start)) == "const") {
      NodeId node = Parsed.Tree.addNode(
          NodeKind::MetaConst, TokenIndex(start), TokenIndex(last),
          static_cast<uint32_t>(Parsed.Tree.size()));
      parseConst(node);
      continue;
    }
    NodeId node =
        Parsed.Tree.addNode(nodeKind, TokenIndex(start), TokenIndex(last),
                            static_cast<uint32_t>(Parsed.Tree.size()));
    parseInstruction(node, info, blockIt->second);
  }
}

void Sema::Impl::parseProcMacroDefinition(NodeId node) {
  Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(node),
                Parsed.Tree.getEndTokenIndex(node));
  if (!cursor.consumeKeyword("proc_macro") || !cursor.consumeKeyword("define"))
    return;
  while (!cursor.atEnd() && !cursor.at(TokenKind::GlobalName))
    cursor.advance();
  if (!cursor.at(TokenKind::GlobalName))
    return;
  ProcMacroDef definition;
  definition.Name = stripSigil(cursor.spelling());
  TokenIndex nameIndex = cursor.getIndex();
  if (llvm::StringRef(definition.Name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, nameIndex, {definition.Name});
  definition.Tokens = &Parsed.Tokens;
  cursor.advance();
  if (cursor.consume(TokenKind::LParen)) {
    definition.ParamsBegin = cursor.getIndex();
    unsigned depth = 1;
    while (!cursor.atEnd() && depth != 0) {
      if (cursor.at(TokenKind::LParen))
        ++depth;
      else if (cursor.at(TokenKind::RParen))
        --depth;
      if (depth != 0)
        cursor.advance();
    }
    definition.ParamsEnd = cursor.previousIndex();
    cursor.advance();
  }
  while (!cursor.atEnd() && !cursor.at(TokenKind::LBrace))
    cursor.advance();
  if (!cursor.at(TokenKind::LBrace))
    return;
  definition.BodyOpen = cursor.getIndex();
  definition.BodyClose = Parsed.Tree.getEndTokenIndex(node);
  ProcMacros[definition.Name] = std::move(definition);
}

void Sema::Impl::prepareProcMacros() {
  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) != NodeKind::MetaProcMacro)
      continue;
    if (!isEnabled(item))
      continue;
    parseProcMacroDefinition(item);
  }
}

Sema::Impl::ProcValue Sema::Impl::toHandle(semir::TypeId type) {
  ProcValue value;
  value.ValueKind = ProcValue::Kind::Type;
  value.ID = type.getRawEncoding();
  return value;
}

Sema::Impl::ProcValue Sema::Impl::evalProcArg(Cursor &cursor) {
  ProcValue value;
  if (cursor.atEnd())
    return value;
  if (cursor.at(TokenKind::MetaName) || cursor.at(TokenKind::LocalName)) {
    std::string name = stripSigil(cursor.spelling());
    cursor.advance();
    auto handle = ProcValueHandles.find(name);
    if (handle != ProcValueHandles.end())
      return handle->second;
    auto it = NamedValues.find(name);
    if (it != NamedValues.end()) {
      value.ValueKind = ProcValue::Kind::Value;
      value.ID = it->second.getRawEncoding();
      return value;
    }
    return value;
  }
  if (cursor.at(TokenKind::String) || cursor.at(TokenKind::CString)) {
    value.ValueKind = ProcValue::Kind::String;
    value.Text = unquote(cursor.spelling());
    cursor.advance();
    return value;
  }
  if (cursor.at(TokenKind::LBracket)) {
    value.ValueKind = ProcValue::Kind::List;
    cursor.advance();
    while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
      ProcValue element = evalProcArg(cursor);
      value.Elements.push_back(element.ID);
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    cursor.consume(TokenKind::RBracket);
    return value;
  }
  if (cursor.atKeyword("type")) {
    cursor.advance();
    return toHandle(parseType(cursor));
  }
  if (cursor.atKeyword("symbol")) {
    cursor.advance();
    value.ValueKind = ProcValue::Kind::Symbol;
    if (cursor.at(TokenKind::GlobalName) || cursor.at(TokenKind::LocalName))
      value.Text = stripSigil(cursor.spelling());
    cursor.advance();
    return value;
  }
  if (cursor.atKeyword("module")) {
    cursor.advance();
    value.ValueKind = ProcValue::Kind::Module;
    return value;
  }
  if (cursor.atKeyword("function")) {
    cursor.advance();
    value.ValueKind = ProcValue::Kind::Function;
    if (cursor.at(TokenKind::GlobalName) || cursor.at(TokenKind::LocalName)) {
      std::string name = stripSigil(cursor.spelling());
      auto it = FunctionNames.find(name);
      if (it != FunctionNames.end())
        value.ID = it->second.getRawEncoding();
      cursor.advance();
    }
    return value;
  }
  if (cursor.atKeyword("block")) {
    cursor.advance();
    value.ValueKind = ProcValue::Kind::Block;
    if (cursor.at(TokenKind::LocalName)) {
      auto it = NamedBlocks.find(stripSigil(cursor.spelling()));
      if (it != NamedBlocks.end())
        value.ID = it->second.getRawEncoding();
      cursor.advance();
    }
    return value;
  }
  if (cursor.at(TokenKind::GlobalName)) {
    value.ValueKind = ProcValue::Kind::Symbol;
    value.Text = stripSigil(cursor.spelling());
    cursor.advance();
    return value;
  }
  if (cursor.at(TokenKind::Identifier)) {
    if (isTypeKeyword(cursor.spelling())) {
      semir::TypeId type = parseType(cursor);
      if (cursor.at(TokenKind::Integer)) {
        value.ValueKind = ProcValue::Kind::Integer;
        uint64_t number = 0;
        cursor.spelling().getAsInteger(10, number);
        value.ID = static_cast<uint32_t>(number);
        cursor.advance();
        (void)type;
        return value;
      }
      return toHandle(type);
    }
    value.ValueKind = ProcValue::Kind::String;
    value.Text = cursor.spelling().str();
    cursor.advance();
    return value;
  }
  cursor.advance();
  return value;
}

Sema::Impl::ProcValue Sema::Impl::evalProcCall(llvm::StringRef callee,
                                               Cursor &cursor) {
  ProcValue result;
  if (!cursor.consume(TokenKind::LParen)) {
    error(DiagnosticID::err_macro_invalid, cursor.getIndex(),
          {"expected '(' in builder call"});
    return result;
  }
  llvm::SmallVector<ProcValue, 8> args;
  while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
    args.push_back(evalProcArg(cursor));
    if (!cursor.consume(TokenKind::Comma))
      break;
  }
  cursor.consume(TokenKind::RParen);

  std::string rewrittenCallee;
  if (callee.starts_with("@pllvm.meta.")) {
    llvm::StringRef suffix =
        callee.drop_front(llvm::StringRef("@pllvm.meta.").size());
    auto typeArgument = [&](size_t index) -> std::optional<semir::TypeId> {
      if (args.size() <= index ||
          args[index].ValueKind != ProcValue::Kind::Type)
        return std::nullopt;
      return semir::TypeId(args[index].ID);
    };
    if (suffix == "type_size" || suffix == "type_align" ||
        suffix.starts_with("type_is_")) {
      std::optional<semir::TypeId> type = typeArgument(0);
      if (!type) {
        error(DiagnosticID::err_builder, cursor.getIndex(),
              {"meta reflection expects a type handle"});
        return result;
      }
      result.ValueKind = ProcValue::Kind::Integer;
      if (suffix == "type_size")
        result.ID = static_cast<uint32_t>(getTypeSize(*type));
      else if (suffix == "type_align")
        result.ID = static_cast<uint32_t>(getTypeAlign(*type));
      else {
        semir::TypeKind kind = Module.Types.get(*type).Kind;
        bool matches = false;
        if (suffix == "type_is_void")
          matches = kind == semir::TypeKind::Void;
        else if (suffix == "type_is_integer")
          matches = kind == semir::TypeKind::Integer;
        else if (suffix == "type_is_float")
          matches = kind == semir::TypeKind::Float;
        else if (suffix == "type_is_pointer")
          matches = kind == semir::TypeKind::Pointer;
        else if (suffix == "type_is_array")
          matches = kind == semir::TypeKind::Array;
        else if (suffix == "type_is_vector")
          matches = kind == semir::TypeKind::Vector;
        else if (suffix == "type_is_struct")
          matches = kind == semir::TypeKind::Struct;
        else if (suffix == "type_is_function")
          matches = kind == semir::TypeKind::Function;
        result.ID = matches ? 1 : 0;
      }
      return result;
    }
    if (suffix == "struct_field_count" || suffix == "array_length" ||
        suffix == "function_param_count") {
      std::optional<semir::TypeId> type = typeArgument(0);
      if (!type) {
        error(DiagnosticID::err_builder, cursor.getIndex(),
              {"meta reflection expects a type handle"});
        return result;
      }
      const semir::Type &record = Module.Types.get(*type);
      result.ValueKind = ProcValue::Kind::Integer;
      if (suffix == "struct_field_count")
        result.ID = record.Kind == semir::TypeKind::Struct ? record.Data1 : 0;
      else if (suffix == "array_length")
        result.ID = record.Kind == semir::TypeKind::Array ? record.Data1 : 0;
      else
        result.ID = record.Kind == semir::TypeKind::Function ? record.Data2 : 0;
      return result;
    }
    if (suffix == "struct_field_type") {
      std::optional<semir::TypeId> type = typeArgument(0);
      const semir::Type &record =
          type ? Module.Types.get(*type) : semir::Type();
      if (!type || args.size() < 2 || record.Kind != semir::TypeKind::Struct ||
          args[1].ID >= record.Data1) {
        error(DiagnosticID::err_builder, cursor.getIndex(),
              {"struct_field_type expects a struct and a valid index"});
        return result;
      }
      return toHandle(
          Module.Types.getTypeList(record.Data0, record.Data1)[args[1].ID]);
    }
    if (suffix == "function_return_type" || suffix == "function_param_type") {
      std::optional<semir::TypeId> type = typeArgument(0);
      const semir::Type &record =
          type ? Module.Types.get(*type) : semir::Type();
      if (!type || record.Kind != semir::TypeKind::Function) {
        error(DiagnosticID::err_builder, cursor.getIndex(),
              {"meta reflection expects a function type"});
        return result;
      }
      if (suffix == "function_return_type")
        return toHandle(semir::TypeId(record.Data0));
      if (args.size() < 2 || args[1].ID >= record.Data2) {
        error(DiagnosticID::err_builder, cursor.getIndex(),
              {"function_param_type expects a valid parameter index"});
        return result;
      }
      return toHandle(
          Module.Types.getTypeList(record.Data1, record.Data2)[args[1].ID]);
    }
    if (suffix == "require_type_size" || suffix == "require_type_align") {
      std::optional<semir::TypeId> type = typeArgument(0);
      if (!type || args.size() < 2 ||
          args[1].ValueKind != ProcValue::Kind::Integer) {
        error(DiagnosticID::err_builder, cursor.getIndex(),
              {"meta reflection check expects a type and an integer"});
        return result;
      }
      uint64_t actual = suffix == "require_type_size" ? getTypeSize(*type)
                                                      : getTypeAlign(*type);
      if (actual != args[1].ID) {
        error(DiagnosticID::err_builder, cursor.getIndex(),
              {"meta reflection check failed: expected " +
               std::to_string(args[1].ID) + ", got " + std::to_string(actual)});
      }
      return result;
    }
    if (suffix == "error" || suffix == "warning") {
      std::string message =
          args.empty() ? "meta package diagnostic" : args[0].Text;
      if (suffix == "error")
        error(DiagnosticID::err_builder, cursor.getIndex(), {message});
      else
        Diagnostics.report(DiagnosticID::warn_unused,
                           Parsed.Tokens.getLocation(cursor.getIndex()),
                           {message});
      return result;
    }
    rewrittenCallee = ("@pllvm." + suffix).str();
    callee = rewrittenCallee;
  }

  auto require = [&](size_t count) { return args.size() >= count; };
  if (callee == "@pllvm.current_module") {
    result.ValueKind = ProcValue::Kind::Module;
    return result;
  }
  if (callee == "@pllvm.function_type") {
    if (!require(2)) {
      error(DiagnosticID::err_builder, cursor.getIndex(),
            {"function_type expects a result type and parameter list"});
      return result;
    }
    semir::TypeId returnType(args[0].ID);
    llvm::SmallVector<semir::TypeId, 0> params;
    if (args[1].ValueKind == ProcValue::Kind::List)
      for (uint32_t id : args[1].Elements)
        params.push_back(semir::TypeId(id));
    bool varArg = args.size() > 2 && args[2].ID != 0;
    return toHandle(Module.Types.addFunction(returnType, params, varArg));
  }
  if (callee == "@pllvm.function") {
    if (!require(3)) {
      error(DiagnosticID::err_builder, cursor.getIndex(),
            {"function expects a module, symbol, and function type"});
      return result;
    }
    semir::TypeId functionType(args[2].ID);
    std::string name = args[1].Text;
    if (FunctionNames.count(name)) {
      error(DiagnosticID::err_duplicate_definition, cursor.getIndex(), {name});
      return result;
    }
    semir::Function function;
    function.Name = Module.Names.add(name);
    function.Type = functionType;
    function.IsExternal = false;
    semir::FunctionId id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(function);
    FunctionNames[name] = id;
    result.ValueKind = ProcValue::Kind::Function;
    result.ID = id.getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.block") {
    if (!require(2)) {
      error(DiagnosticID::err_builder, cursor.getIndex(),
            {"block expects a function and a name"});
      return result;
    }
    semir::FunctionId functionId(args[0].ID);
    semir::Function &function = Module.Functions[functionId.getRawEncoding()];
    std::string name = args[1].Text;
    semir::BlockId block =
        Module.Blocks.add(Module.Names.add(name), functionId);
    function.Blocks.push_back(block);
    result.ValueKind = ProcValue::Kind::Block;
    result.ID = block.getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.param") {
    if (!require(2)) {
      error(DiagnosticID::err_builder, cursor.getIndex(),
            {"param expects a block and a type"});
      return result;
    }
    semir::BlockId block(args[0].ID);
    semir::TypeId type(args[1].ID);
    semir::FunctionId functionId = Module.Blocks.get(block).Parent;
    semir::Function &function = Module.Functions[functionId.getRawEncoding()];
    std::string name = args.size() > 2 ? args[2].Text : "";
    semir::ValueId value =
        Module.Values.add(semir::ValueKind::Argument, type,
                          static_cast<uint32_t>(function.Params.size()));
    function.Params.push_back(value);
    function.ParamNames.push_back(Module.Names.add(name));
    function.ParamAttributes.emplace_back();
    result.ValueKind = ProcValue::Kind::Value;
    result.ID = value.getRawEncoding();
    NamedValues[name] = value;
    return result;
  }
  if (callee == "@pllvm.ret") {
    if (!require(2)) {
      error(DiagnosticID::err_builder, cursor.getIndex(),
            {"ret expects a block and a value"});
      return result;
    }
    semir::BlockId block(args[0].ID);
    semir::ValueId operand(args[1].ID);
    semir::InstId inst = Module.Insts.add(semir::Opcode::Ret, Module.VoidType,
                                          {operand}, NodeId());
    Module.Blocks.addInstruction(block, inst);
    result.ValueKind = ProcValue::Kind::Invalid;
    return result;
  }
  semir::Opcode opcode = parseOpcode(callee.drop_front(7));
  if (callee.starts_with("@pllvm.") && opcode != semir::Opcode::Unreachable) {
    if (!require(3)) {
      error(DiagnosticID::err_builder, cursor.getIndex(),
            {"builder arithmetic expects a block and two operands"});
      return result;
    }
    semir::BlockId block(args[0].ID);
    semir::ValueId lhs(args[1].ID);
    semir::ValueId rhs(args[2].ID);
    semir::TypeId type = Module.Values.get(lhs).Type;
    std::string name = args.size() > 3 ? args[3].Text : "";
    semir::InstId inst = Module.Insts.add(opcode, type, {lhs, rhs}, NodeId());
    Module.Blocks.addInstruction(block, inst);
    semir::ValueId value = Module.Values.add(semir::ValueKind::Instruction,
                                             type, inst.getRawEncoding());
    NamedValues[name] = value;
    result.ValueKind = ProcValue::Kind::Value;
    result.ID = value.getRawEncoding();
    return result;
  }

  error(DiagnosticID::err_builder, cursor.getIndex(),
        {"unknown builder intrinsic '" + callee.str() + "'"});
  return result;
}

void Sema::Impl::executeProcMacro(llvm::StringRef name, Cursor &invocation,
                                  semir::BlockId currentBlock,
                                  TokenIndex location) {
  auto macroIt = ProcMacros.find(name);
  if (macroIt == ProcMacros.end()) {
    error(DiagnosticID::err_macro_invalid, location, {"unknown proc macro"});
    return;
  }
  const ProcMacroDef &definition = macroIt->second;
  llvm::SmallVector<ProcValue, 4> arguments;
  if (!invocation.consume(TokenKind::LParen)) {
    error(DiagnosticID::err_macro_invalid, location,
          {"expected '(' after proc macro name"});
    return;
  }
  while (!invocation.atEnd() && !invocation.at(TokenKind::RParen)) {
    arguments.push_back(evalProcArg(invocation));
    if (!invocation.consume(TokenKind::Comma))
      break;
  }
  invocation.consume(TokenKind::RParen);

  Cursor params(*definition.Tokens, definition.ParamsBegin,
                definition.ParamsEnd);
  llvm::SmallVector<ProcMacroParam, 4> parameters;
  while (!params.atEnd()) {
    ProcMacroParam parameter;
    if (params.at(TokenKind::Identifier)) {
      parameter.MetaType = params.spelling().str();
      params.advance();
    }
    if (params.at(TokenKind::MetaName)) {
      parameter.Name = stripSigil(params.spelling());
      params.advance();
    }
    parameters.push_back(std::move(parameter));
    if (!params.consume(TokenKind::Comma))
      break;
  }
  if (parameters.size() != arguments.size()) {
    error(DiagnosticID::err_macro_invalid, location,
          {"proc macro argument count mismatch"});
    return;
  }

  NamedValues.clear();
  NamedBlocks.clear();
  for (size_t i = 0; i != parameters.size(); ++i) {
    if (!parameters[i].Name.empty()) {
      semir::ValueId value =
          Module.Values.add(semir::ValueKind::Constant, Module.VoidType, 0);
      // Store proc values in a separate table keyed by name.
      NamedValues[parameters[i].Name] = value;
      ProcValueHandles[parameters[i].Name] = arguments[i];
    }
  }
  (void)currentBlock;

  Cursor body(*definition.Tokens,
              TokenIndex(definition.BodyOpen.getRawEncoding() + 1),
              definition.BodyClose);
  while (!body.atEnd()) {
    std::string resultName;
    if ((body.at(TokenKind::MetaName) || body.at(TokenKind::LocalName)) &&
        body.peek(1).Kind == TokenKind::Equal) {
      resultName = stripSigil(body.spelling());
      body.advance(2);
    }
    if (body.atKeyword("ret")) {
      body.advance();
      if (body.atKeyword("void"))
        body.advance();
      break;
    }
    if (body.atKeyword("call")) {
      body.advance();
      // Skip the meta return type.
      if ((body.at(TokenKind::Identifier) && isTypeKeyword(body.spelling())) ||
          body.atKeyword("module") || body.atKeyword("function") ||
          body.atKeyword("block") || body.atKeyword("value") ||
          body.atKeyword("type")) {
        if (body.at(TokenKind::Identifier) && isTypeKeyword(body.spelling()))
          (void)parseType(body);
        else
          body.advance();
      }
      if (!body.at(TokenKind::GlobalName)) {
        error(DiagnosticID::err_expected_global, body.getIndex());
        break;
      }
      std::string callee = body.spelling().str();
      uint32_t callLine = definition.Tokens->getLine(body.getIndex());
      body.advance();
      ProcValue value = evalProcCall(callee, body);
      if (!resultName.empty())
        ProcValueHandles[resultName] = value;
      // Skip trailing attributes or metadata attached to this line.
      while (!body.atEnd() &&
             definition.Tokens->getLine(body.getIndex()) == callLine)
        body.advance();
      continue;
    }
    body.advance();
  }
  ProcValueHandles.clear();
}

void Sema::Impl::parseMetaFunction(NodeId node) {
  Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(node),
                Parsed.Tree.getEndTokenIndex(node));
  if (!cursor.consumeKeyword("meta") || !cursor.consumeKeyword("define"))
    return;
  semir::TypeId returnType = parseType(cursor);
  while (!cursor.atEnd() && !cursor.at(TokenKind::GlobalName))
    cursor.advance();
  if (!cursor.at(TokenKind::GlobalName))
    return;
  (void)returnType;
  MetaFunctionDef definition;
  definition.Name = stripSigil(cursor.spelling());
  TokenIndex nameIndex = cursor.getIndex();
  if (llvm::StringRef(definition.Name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, nameIndex, {definition.Name});
  definition.Tokens = &Parsed.Tokens;
  cursor.advance();
  if (cursor.consume(TokenKind::LParen)) {
    definition.ParamsBegin = cursor.getIndex();
    unsigned depth = 1;
    while (!cursor.atEnd() && depth != 0) {
      if (cursor.at(TokenKind::LParen))
        ++depth;
      else if (cursor.at(TokenKind::RParen))
        --depth;
      if (depth != 0)
        cursor.advance();
    }
    definition.ParamsEnd = cursor.previousIndex();
    cursor.advance();
  }
  while (!cursor.atEnd() && !cursor.at(TokenKind::LBrace))
    cursor.advance();
  if (!cursor.at(TokenKind::LBrace))
    return;
  definition.BodyOpen = cursor.getIndex();
  definition.BodyClose = Parsed.Tree.getEndTokenIndex(node);
  MetaFunctions[definition.Name] = std::move(definition);
}

void Sema::Impl::prepareMetaFunctions() {
  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) != NodeKind::MetaDefine)
      continue;
    if (!isEnabled(item))
      continue;
    parseMetaFunction(item);
  }
}

void Sema::Impl::importMetaDefinitions() {
  for (const ImportedModule &import : Options.ImportedModules) {
    if (!import.Meta)
      continue;
    auto exposedName = [&](llvm::StringRef sourceName) {
      if (import.Selected.empty())
        return sourceName;
      for (const auto &selected : import.Selected)
        if (selected.first == sourceName)
          return llvm::StringRef(selected.second.empty() ? selected.first
                                                         : selected.second);
      return llvm::StringRef();
    };
    for (const auto &entry : import.Meta->MetaFunctions) {
      llvm::StringRef localName = exposedName(entry.getKey());
      if (localName.empty())
        continue;
      MetaFunctionDef definition = entry.getValue();
      definition.Name = localName.str();
      MetaFunctions.try_emplace(localName, std::move(definition));
      if (!import.Path.empty()) {
        std::string qualified = import.Path + "." + entry.getKey().str();
        MetaFunctionDef qualifiedDefinition = entry.getValue();
        qualifiedDefinition.Name = qualified;
        MetaFunctions.try_emplace(qualified, std::move(qualifiedDefinition));
      }
      if (!import.Alias.empty()) {
        std::string qualified = import.Alias + "." + entry.getKey().str();
        MetaFunctionDef qualifiedDefinition = entry.getValue();
        qualifiedDefinition.Name = qualified;
        MetaFunctions.try_emplace(qualified, std::move(qualifiedDefinition));
      }
    }
    for (const auto &entry : import.Meta->ProcMacros) {
      llvm::StringRef localName = exposedName(entry.getKey());
      if (localName.empty())
        continue;
      ProcMacroDef definition = entry.getValue();
      definition.Name = localName.str();
      ProcMacros.try_emplace(localName, std::move(definition));
      if (!import.Path.empty()) {
        std::string qualified = import.Path + "." + entry.getKey().str();
        ProcMacroDef qualifiedDefinition = entry.getValue();
        qualifiedDefinition.Name = qualified;
        ProcMacros.try_emplace(qualified, std::move(qualifiedDefinition));
      }
      if (!import.Alias.empty()) {
        std::string qualified = import.Alias + "." + entry.getKey().str();
        ProcMacroDef qualifiedDefinition = entry.getValue();
        qualifiedDefinition.Name = qualified;
        ProcMacros.try_emplace(qualified, std::move(qualifiedDefinition));
      }
    }
  }
}

std::optional<llvm::APInt>
Sema::Impl::evaluateMetaFunctionJIT(const MetaFunctionDef &definition) {
  auto jitOrErr = meta::JIT::create();
  if (!jitOrErr)
    return std::nullopt;
  std::unique_ptr<meta::JIT> jit = std::move(*jitOrErr);
  builder::Builder builder(jit->getContext(), "pllvm-meta");
  builder::Handle i64 = builder.integerType(64);
  builder::Handle functionType =
      builder.functionType(i64, llvm::ArrayRef<builder::Handle>());
  builder::Handle function = builder.function(functionType, definition.Name);
  builder::Handle block = builder.block(function, "entry");
  if (i64 == builder::InvalidHandle || function == builder::InvalidHandle ||
      block == builder::InvalidHandle)
    return std::nullopt;

  llvm::StringMap<builder::Handle> values;
  Cursor body(*definition.Tokens,
              TokenIndex(definition.BodyOpen.getRawEncoding() + 1),
              definition.BodyClose);
  auto operand = [&](Cursor &cursor) -> std::optional<builder::Handle> {
    if (cursor.at(TokenKind::LocalName)) {
      std::string name = stripSigil(cursor.spelling());
      cursor.advance();
      auto it = values.find(name);
      if (it == values.end())
        return std::nullopt;
      return it->second;
    }
    if (cursor.at(TokenKind::Integer)) {
      llvm::StringRef text = cursor.spelling();
      cursor.advance();
      uint64_t value = 0;
      if (text.getAsInteger(10, value))
        return std::nullopt;
      builder::Handle constant = builder.constantInteger(i64, value);
      return constant == builder::InvalidHandle
                 ? std::nullopt
                 : std::optional<builder::Handle>(constant);
    }
    return std::nullopt;
  };

  while (!body.atEnd()) {
    if (body.at(TokenKind::LocalName) &&
        body.peek(1).Kind == TokenKind::Equal) {
      std::string result = stripSigil(body.spelling());
      uint32_t line = definition.Tokens->getLine(body.getIndex());
      body.advance(2);
      std::string opcode = body.spelling().str();
      body.advance();
      while (!body.atEnd() && body.at(TokenKind::Identifier) &&
             isTypeKeyword(body.spelling()))
        body.advance();
      auto lhs = operand(body);
      if (!lhs || !body.consume(TokenKind::Comma))
        return std::nullopt;
      auto rhs = operand(body);
      if (!rhs)
        return std::nullopt;
      builder::Handle value = builder::InvalidHandle;
      if (opcode == "add")
        value = builder.add(block, *lhs, *rhs);
      else if (opcode == "sub")
        value = builder.sub(block, *lhs, *rhs);
      else if (opcode == "mul")
        value = builder.mul(block, *lhs, *rhs);
      else
        return std::nullopt;
      if (value == builder::InvalidHandle)
        return std::nullopt;
      values[result] = value;
      while (!body.atEnd() &&
             definition.Tokens->getLine(body.getIndex()) == line)
        body.advance();
      continue;
    }
    if (body.atKeyword("ret")) {
      body.advance();
      while (!body.atEnd() && body.at(TokenKind::Identifier) &&
             isTypeKeyword(body.spelling()))
        body.advance();
      auto result = operand(body);
      if (!result || builder.ret(block, *result) != builder::InvalidHandle)
        return std::nullopt;
      std::string errorText;
      if (!builder.verify(errorText))
        return std::nullopt;
      if (llvm::Error error = jit->addModule(builder.takeModule())) {
        llvm::consumeError(std::move(error));
        return std::nullopt;
      }
      auto value = jit->callInt(definition.Name, {});
      if (!value) {
        llvm::consumeError(value.takeError());
        return std::nullopt;
      }
      return llvm::APInt(64, static_cast<uint64_t>(*value), true);
    }
    body.advance();
  }
  return std::nullopt;
}

std::optional<llvm::APInt>
Sema::Impl::evaluateMetaFunction(llvm::StringRef name, TokenIndex location) {
  auto cached = MetaFunctionCache.find(name);
  if (cached != MetaFunctionCache.end())
    return cached->second;
  auto definitionIt = MetaFunctions.find(name);
  if (definitionIt == MetaFunctions.end())
    return std::nullopt;
  if (auto jitValue = evaluateMetaFunctionJIT(definitionIt->second)) {
    MetaFunctionCache[name] = *jitValue;
    return jitValue;
  }
  if (MetaFunctionActive.contains(name)) {
    error(DiagnosticID::err_meta_cycle, location, {name.str()});
    return std::nullopt;
  }
  MetaFunctionActive.insert(name);
  const MetaFunctionDef &definition = definitionIt->second;

  llvm::StringMap<llvm::APInt> values;
  std::function<llvm::APInt(Cursor &)> readOperand;
  readOperand = [&](Cursor &cursor) -> llvm::APInt {
    if (cursor.at(TokenKind::MetaName)) {
      std::string variable = stripSigil(cursor.spelling());
      cursor.advance();
      auto it = ConstValues.find(variable);
      if (it != ConstValues.end()) {
        const semir::Constant &constant =
            Module.Constants.get(it->second.Value);
        if (constant.Kind == semir::ConstantKind::Integer)
          return Module.Constants.getInteger(it->second.Value);
      }
      auto bound = values.find(variable);
      if (bound != values.end())
        return bound->second;
      return llvm::APInt(64, 0);
    }
    if (cursor.at(TokenKind::LocalName)) {
      std::string variable = stripSigil(cursor.spelling());
      cursor.advance();
      auto it = values.find(variable);
      if (it != values.end())
        return it->second;
      return llvm::APInt(64, 0);
    }
    if (cursor.at(TokenKind::Integer)) {
      llvm::StringRef text = cursor.spelling();
      cursor.advance();
      unsigned radix = 10;
      if (text.starts_with("0x") || text.starts_with("0X")) {
        text = text.drop_front(2);
        radix = 16;
      }
      return llvm::APInt(64, text, radix);
    }
    if (cursor.at(TokenKind::Minus)) {
      cursor.advance();
      return -readOperand(cursor);
    }
    cursor.advance();
    return llvm::APInt(64, 0);
  };

  Cursor body(*definition.Tokens,
              TokenIndex(definition.BodyOpen.getRawEncoding() + 1),
              definition.BodyClose);
  while (!body.atEnd()) {
    if (body.at(TokenKind::LocalName) &&
        body.peek(1).Kind == TokenKind::Equal) {
      std::string result = stripSigil(body.spelling());
      uint32_t operationLine = definition.Tokens->getLine(body.getIndex());
      body.advance(2);
      std::string opcode = body.spelling().str();
      body.advance();
      while (!body.atEnd() && body.at(TokenKind::Identifier) &&
             isTypeKeyword(body.spelling()))
        (void)parseType(body);
      llvm::APInt lhs = readOperand(body);
      body.consume(TokenKind::Comma);
      llvm::APInt rhs = readOperand(body);
      if (opcode == "add")
        values[result] = lhs + rhs;
      else if (opcode == "sub")
        values[result] = lhs - rhs;
      else if (opcode == "mul")
        values[result] = lhs * rhs;
      else if (opcode == "udiv" || opcode == "sdiv")
        values[result] = rhs.isZero() ? llvm::APInt(64, 0) : lhs.udiv(rhs);
      else if (opcode == "urem" || opcode == "srem")
        values[result] = rhs.isZero() ? llvm::APInt(64, 0) : lhs.urem(rhs);
      else if (opcode == "shl")
        values[result] = lhs << rhs.getLimitedValue(63);
      else if (opcode == "lshr")
        values[result] = lhs.lshr(rhs.getLimitedValue(63));
      else if (opcode == "ashr")
        values[result] = lhs.ashr(rhs.getLimitedValue(63));
      else if (opcode == "and")
        values[result] = lhs & rhs;
      else if (opcode == "or")
        values[result] = lhs | rhs;
      else if (opcode == "xor")
        values[result] = lhs ^ rhs;
      else
        values[result] = lhs;
      while (!body.atEnd() &&
             definition.Tokens->getLine(body.getIndex()) == operationLine)
        body.advance();
      continue;
    }
    if (body.atKeyword("ret")) {
      body.advance();
      while (!body.atEnd() && body.at(TokenKind::Identifier) &&
             isTypeKeyword(body.spelling()))
        (void)parseType(body);
      if (body.atKeyword("void")) {
        body.advance();
        MetaFunctionActive.erase(name);
        return llvm::APInt(1, 0);
      }
      llvm::APInt result = readOperand(body);
      MetaFunctionCache[name] = result;
      MetaFunctionActive.erase(name);
      return result;
    }
    body.advance();
  }
  MetaFunctionActive.erase(name);
  return std::nullopt;
}

void Sema::Impl::prepareMetadata() {
  struct Pending {
    NodeId Item;
    std::string Name;
    bool Named = false;
  };
  llvm::SmallVector<Pending, 0> pending;
  for (NodeId item : Parsed.Items) {
    NodeKind kind = Parsed.Tree.getNodeKind(item);
    if (kind != NodeKind::MetadataDefinition && kind != NodeKind::NamedMetadata)
      continue;
    Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(item),
                  Parsed.Tree.getEndTokenIndex(item));
    if (!cursor.at(TokenKind::MetadataName))
      continue;
    std::string name = cursor.spelling().str();
    if (MetadataDefs.count(name))
      continue;
    semir::MetadataId id(static_cast<uint32_t>(Module.Metadata.size()));
    semir::Metadata placeholder;
    placeholder.Kind = semir::MetadataKind::Node;
    Module.Metadata.add(placeholder);
    MetadataDefs[name] = id;
    pending.push_back({item, name, kind == NodeKind::NamedMetadata});
  }

  std::function<semir::MetadataId(Cursor &)> parseMetadataValue;
  parseMetadataValue = [&](Cursor &cursor) -> semir::MetadataId {
    if (cursor.at(TokenKind::MetadataName)) {
      std::string name = cursor.spelling().str();
      cursor.advance();
      auto found = MetadataDefs.find(name);
      if (found != MetadataDefs.end())
        return found->second;
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Node;
      return Module.Metadata.add(node);
    }
    if (cursor.at(TokenKind::Exclaim) &&
        cursor.peek(1).Kind == TokenKind::String) {
      cursor.advance();
    }
    if (cursor.at(TokenKind::String)) {
      semir::Metadata node;
      node.Kind = semir::MetadataKind::String;
      node.Name = Module.Names.add(unquote(cursor.spelling()));
      cursor.advance();
      return Module.Metadata.add(node);
    }
    if (cursor.at(TokenKind::Identifier) &&
        isIntegerTypeName(cursor.spelling())) {
      unsigned width = 32;
      cursor.spelling().drop_front().getAsInteger(10, width);
      cursor.advance();
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Integer;
      node.Data0 = width;
      if (cursor.at(TokenKind::Integer)) {
        cursor.spelling().getAsInteger(0, node.IntValue);
        cursor.advance();
      }
      return Module.Metadata.add(node);
    }
    if (cursor.atKeyword("null")) {
      cursor.advance();
      return Module.Metadata.add(
          {semir::MetadataKind::Node, semir::NameId(), 0, 0, 0, {}});
    }
    if (cursor.at(TokenKind::Exclaim) &&
        cursor.peek(1).Kind == TokenKind::LBrace) {
      cursor.advance(2);
      llvm::SmallVector<semir::MetadataId, 0> operands;
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
        operands.push_back(parseMetadataValue(cursor));
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(TokenKind::RBrace);
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Node;
      node.Operands.append(operands.begin(), operands.end());
      return Module.Metadata.add(node);
    }
    cursor.advance();
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Node;
    return Module.Metadata.add(node);
  };

  for (const Pending &entry : pending) {
    Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(entry.Item),
                  Parsed.Tree.getEndTokenIndex(entry.Item));
    cursor.advance();
    cursor.consume(TokenKind::Equal);
    while (cursor.atKeyword("distinct"))
      cursor.advance();
    semir::MetadataId id = MetadataDefs[entry.Name];
    if (entry.Named) {
      cursor.consume(TokenKind::Exclaim);
      if (!cursor.consume(TokenKind::LBrace))
        continue;
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Named;
      node.Name = Module.Names.add(entry.Name.substr(1));
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
        node.Operands.push_back(parseMetadataValue(cursor));
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(TokenKind::RBrace);
      Module.Metadata.get(id) = std::move(node);
      continue;
    }
    cursor.consume(TokenKind::Exclaim);
    if (!cursor.consume(TokenKind::LBrace))
      continue;
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Node;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
      node.Operands.push_back(parseMetadataValue(cursor));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    cursor.consume(TokenKind::RBrace);
    Module.Metadata.get(id) = std::move(node);
  }
}

void Sema::Impl::prepareFunctions() {
  for (NodeId item : Parsed.Items) {
    NodeKind kind = Parsed.Tree.getNodeKind(item);
    if (kind != NodeKind::FunctionDecl && kind != NodeKind::FunctionDefinition)
      continue;
    if (!isEnabled(item))
      continue;
    FunctionInfo info;
    info.Node = item;
    info.HasBody = kind == NodeKind::FunctionDefinition;
    parseFunctionHeader(item, info);
    if (info.ID.isValid())
      FunctionInfos.push_back(std::move(info));
  }
}

void Sema::Impl::parseLinkageAndVisibility(Cursor &cursor,
                                           semir::Linkage &linkage,
                                           semir::Visibility &visibility,
                                           bool &dsoLocal) {
  while (!cursor.atEnd()) {
    llvm::StringRef word = cursor.spelling();
    if (word == "private") {
      linkage = semir::Linkage::Private;
      cursor.advance();
    } else if (word == "internal") {
      linkage = semir::Linkage::Internal;
      cursor.advance();
    } else if (word == "available_externally") {
      linkage = semir::Linkage::AvailableExternally;
      cursor.advance();
    } else if (word == "linkonce") {
      linkage = semir::Linkage::LinkOnceAny;
      cursor.advance();
      if (cursor.atKeyword("odr")) {
        linkage = semir::Linkage::LinkOnceODR;
        cursor.advance();
      }
    } else if (word == "linkonce_odr") {
      linkage = semir::Linkage::LinkOnceODR;
      cursor.advance();
    } else if (word == "weak") {
      linkage = semir::Linkage::WeakAny;
      cursor.advance();
      if (cursor.atKeyword("odr")) {
        linkage = semir::Linkage::WeakODR;
        cursor.advance();
      }
    } else if (word == "weak_odr") {
      linkage = semir::Linkage::WeakODR;
      cursor.advance();
    } else if (word == "common") {
      linkage = semir::Linkage::Common;
      cursor.advance();
    } else if (word == "appending") {
      linkage = semir::Linkage::Appending;
      cursor.advance();
    } else if (word == "extern_weak") {
      linkage = semir::Linkage::ExternalWeak;
      cursor.advance();
    } else if (word == "hidden") {
      visibility = semir::Visibility::Hidden;
      cursor.advance();
    } else if (word == "protected") {
      visibility = semir::Visibility::Protected;
      cursor.advance();
    } else if (word == "default") {
      visibility = semir::Visibility::Default;
      cursor.advance();
    } else if (word == "dso_local") {
      dsoLocal = true;
      cursor.advance();
    } else if (word == "dso_preemptable") {
      dsoLocal = false;
      cursor.advance();
    } else {
      break;
    }
  }
}

bool Sema::Impl::isAttributeKeyword(llvm::StringRef spelling) const {
  return llvm::StringSwitch<bool>(spelling)
      .Cases({"alwaysinline",
              "builtin",
              "cold",
              "convergent",
              "disable_sanitizer_instrumentation",
              "fn_ret_thunk_extern",
              "hot",
              "inaccessiblememonly",
              "inaccessiblemem_or_argmemonly",
              "inlinehint",
              "jumptable",
              "minsize",
              "mustprogress",
              "may_unwind",
              "maybe_undef",
              "no_default_attributes",
              "naked",
              "nobuiltin",
              "nocallback",
              "nocf_check",
              "noduplicate",
              "nofree",
              "noimplicitfloat",
              "noinline",
              "nomerge",
              "nonlazybind",
              "noprofile",
              "norecurse",
              "noredzone",
              "noreturn",
              "norewrite",
              "nosanitize_bounds",
              "nosanitize_coverage",
              "nosync",
              "nounwind",
              "null_pointer_is_valid",
              "optnone",
              "optsize",
              "readnone",
              "readonly",
              "returns_twice",
              "sanitize_address",
              "sanitize_hwaddress",
              "sanitize_memory",
              "sanitize_memtag",
              "sanitize_thread",
              "speculatable",
              "speculative_load_hardening",
              "ssp",
              "sspreq",
              "sspstrong",
              "strictfp",
              "uwtable",
              "willreturn",
              "noundef",
              "signext",
              "zeroext",
              "inreg",
              "noalias",
              "nonnull",
              "swiftself",
              "swifterror",
              "swiftasync",
              "immarg",
              "nest",
              "returned",
              "byval",
              "byref",
              "preallocated",
              "inalloca",
              "sret",
              "elementtype",
              "align",
              "dereferenceable",
              "dereferenceable_or_null",
              "range",
              "captures",
              "allocsize",
              "allockind",
              "allocptr",
              "memory",
              "vscale_range",
              "frame-pointer",
              "stack-protector",
              "target-cpu",
              "target-features",
              "tune-cpu",
              "no-profile",
              "skipprofile"},
             true)
      .Default(false);
}

bool Sema::Impl::isTypeKeyword(llvm::StringRef spelling) const {
  return spelling == "void" || spelling == "ptr" || spelling == "label" ||
         spelling == "token" || spelling == "metadata" || spelling == "str" ||
         spelling == "list" || spelling == "target" || spelling == "vscale" ||
         isIntegerTypeName(spelling) || isFloatTypeName(spelling);
}

void Sema::Impl::parseAttributes(
    Cursor &cursor, llvm::SmallVectorImpl<semir::AttributeId> &attrs,
    bool stopAtBrace) {
  while (!cursor.atEnd()) {
    if (stopAtBrace && cursor.at(TokenKind::LBrace))
      break;
    if (cursor.at(TokenKind::Comma)) {
      cursor.advance();
      continue;
    }
    if (cursor.at(TokenKind::AttrGroup)) {
      unsigned group = 0;
      llvm::StringRef number = cursor.spelling().drop_front();
      if (!number.getAsInteger(10, group)) {
        auto it = AttributeGroups.find(group);
        if (it != AttributeGroups.end())
          attrs.append(it->second.begin(), it->second.end());
      }
      cursor.advance();
      continue;
    }
    semir::AttributeId attr = parseSingleAttribute(cursor);
    if (attr.isValid())
      attrs.push_back(attr);
    else if (!cursor.atEnd() && !cursor.at(TokenKind::LBrace) &&
             !cursor.at(TokenKind::Comma))
      cursor.advance();
  }
}

semir::AttributeId Sema::Impl::parseSingleAttribute(Cursor &cursor) {
  if (cursor.atEnd())
    return {};
  if (cursor.at(TokenKind::String)) {
    std::string text = unquote(cursor.spelling());
    cursor.advance();
    semir::Attribute attr;
    attr.Kind = semir::AttributeKind::String;
    attr.Name = Module.Names.add(text);
    return Module.Attributes.add(attr);
  }
  if (cursor.atKeyword("align")) {
    cursor.advance();
    uint64_t value = 0;
    cursor.spelling().getAsInteger(10, value);
    cursor.advance();
    semir::Attribute attr;
    attr.Kind = semir::AttributeKind::Integer;
    attr.Name = Module.Names.add("align");
    attr.Value = value;
    return Module.Attributes.add(attr);
  }
  if (cursor.at(TokenKind::Identifier) || cursor.at(TokenKind::AttrGroup)) {
    std::string name = cursor.spelling().str();
    cursor.advance();
    semir::Attribute attr;
    attr.Kind = semir::AttributeKind::Enum;
    attr.Name = Module.Names.add(name);
    if (cursor.at(TokenKind::LParen)) {
      cursor.advance();
      if (isTypeStart(cursor.peek())) {
        attr.Type = parseType(cursor);
        attr.Kind = semir::AttributeKind::Type;
      }
      if (cursor.at(TokenKind::Integer)) {
        uint64_t value = 0;
        cursor.spelling().getAsInteger(10, value);
        attr.Value = value;
        attr.Kind = semir::AttributeKind::Integer;
        cursor.advance();
      }
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen))
        cursor.advance();
      cursor.consume(TokenKind::RParen);
    } else if (cursor.consume(TokenKind::Equal)) {
      if (cursor.at(TokenKind::String)) {
        std::string value = unquote(cursor.spelling());
        attr.Kind = semir::AttributeKind::String;
        attr.Name = Module.Names.add(name + "=" + value);
        cursor.advance();
      } else if (cursor.at(TokenKind::Integer)) {
        cursor.spelling().getAsInteger(10, attr.Value);
        attr.Kind = semir::AttributeKind::Integer;
        cursor.advance();
      }
    }
    return Module.Attributes.add(attr);
  }
  return {};
}

void Sema::Impl::parseFunctionHeader(NodeId node, FunctionInfo &info) {
  Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(node),
                Parsed.Tree.getEndTokenIndex(node));
  bool isDefinition =
      Parsed.Tree.getNodeKind(node) == NodeKind::FunctionDefinition;
  if (!cursor.consumeKeyword(isDefinition ? "define" : "declare")) {
    error(DiagnosticID::err_expected_token, cursor.getIndex(),
          {isDefinition ? "define" : "declare", cursor.spelling().str()});
    return;
  }

  semir::Linkage linkage = semir::Linkage::External;
  semir::Visibility visibility = semir::Visibility::Default;
  bool dsoLocal = false;
  parseLinkageAndVisibility(cursor, linkage, visibility, dsoLocal);

  semir::CallingConv cc = semir::CallingConv::C;
  while (!cursor.atEnd()) {
    if (cursor.atKeyword("ccc")) {
      cc = semir::CallingConv::C;
      cursor.advance();
    } else if (cursor.atKeyword("fastcc")) {
      cc = semir::CallingConv::Fast;
      cursor.advance();
    } else if (cursor.atKeyword("coldcc")) {
      cc = semir::CallingConv::Cold;
      cursor.advance();
    } else if (cursor.atKeyword("swiftcc")) {
      cc = semir::CallingConv::Swift;
      cursor.advance();
    } else if (cursor.atKeyword("tailcc")) {
      cc = semir::CallingConv::Tail;
      cursor.advance();
    } else if (cursor.atKeyword("cc")) {
      cursor.advance();
      uint64_t value = 0;
      cursor.spelling().getAsInteger(10, value);
      cc = static_cast<semir::CallingConv>(value);
      cursor.advance();
    } else {
      break;
    }
  }

  llvm::SmallVector<semir::AttributeId, 0> returnAttrs;
  while (!cursor.atEnd() && isAttributeKeyword(cursor.spelling()) &&
         !isTypeStart(cursor.peek())) {
    semir::AttributeId attr = parseSingleAttribute(cursor);
    if (attr.isValid())
      returnAttrs.push_back(attr);
  }
  // Attribute keywords can also precede the type; parse them conservatively.
  while (!cursor.atEnd() && isAttributeKeyword(cursor.spelling()) &&
         !isIntegerTypeName(cursor.spelling()) &&
         !isFloatTypeName(cursor.spelling()) && cursor.spelling() != "void" &&
         cursor.spelling() != "ptr" && cursor.spelling() != "label" &&
         cursor.spelling() != "token" && cursor.spelling() != "metadata") {
    semir::AttributeId attr = parseSingleAttribute(cursor);
    if (attr.isValid())
      returnAttrs.push_back(attr);
    else
      break;
  }

  if (cursor.atEnd()) {
    error(DiagnosticID::err_unexpected_eof, cursor.getIndex());
    return;
  }
  semir::TypeId returnType = parseType(cursor);
  if (!cursor.at(TokenKind::GlobalName)) {
    error(DiagnosticID::err_expected_global, cursor.getIndex());
    return;
  }
  std::string name = stripSigil(cursor.spelling());
  TokenIndex nameIndex = cursor.getIndex();
  if (llvm::StringRef(name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, nameIndex, {name});
  if (llvm::StringRef(name).starts_with("llvm.")) {
    llvm::Intrinsic::ID intrinsic = llvm::Intrinsic::lookupIntrinsicID(name);
    if (intrinsic == llvm::Intrinsic::not_intrinsic) {
      error(DiagnosticID::err_invalid_intrinsic, nameIndex, {name});
    } else {
      llvm::StringRef triple = Options.TargetTriple;
      auto checkTarget = [&](llvm::StringRef prefix, llvm::StringRef arch) {
        if (llvm::StringRef(name).starts_with(prefix) &&
            !triple.starts_with(arch))
          error(DiagnosticID::err_invalid_intrinsic, nameIndex,
                {name + " is not available for target " + triple.str()});
      };
      checkTarget("llvm.x86.", "x86_64");
      checkTarget("llvm.aarch64.", "aarch64");
      checkTarget("llvm.riscv.", "riscv");
    }
  }
  if (GlobalNames.count(name) || AliasNames.contains(name)) {
    error(DiagnosticID::err_duplicate_definition, nameIndex, {name});
    return;
  }
  cursor.advance();
  // Template arguments on a definition are not part of ordinary function
  // syntax; skip them and diagnose later in the template path.
  if (cursor.at(TokenKind::Less)) {
    unsigned depth = 0;
    do {
      if (cursor.at(TokenKind::Less))
        ++depth;
      else if (cursor.at(TokenKind::Greater))
        --depth;
      cursor.advance();
    } while (!cursor.atEnd() && depth != 0);
  }

  llvm::SmallVector<semir::TypeId, 0> paramTypes;
  llvm::SmallVector<std::string, 0> paramNames;
  llvm::SmallVector<llvm::SmallVector<semir::AttributeId, 0>, 0> paramAttrs;
  bool varArg = false;
  if (expect(cursor, TokenKind::LParen, "(")) {
    while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
      if (cursor.at(TokenKind::Ellipsis)) {
        varArg = true;
        cursor.advance();
        break;
      }
      llvm::SmallVector<semir::AttributeId, 0> attrs;
      while (!cursor.atEnd() && isAttributeKeyword(cursor.spelling()) &&
             !isTypeKeyword(cursor.spelling()))
        if (semir::AttributeId attr = parseSingleAttribute(cursor);
            attr.isValid())
          attrs.push_back(attr);
      semir::TypeId paramType = parseType(cursor);
      while (!cursor.atEnd() && isAttributeKeyword(cursor.spelling()) &&
             !cursor.at(TokenKind::LocalName) &&
             !isTypeKeyword(cursor.spelling())) {
        if (semir::AttributeId attr = parseSingleAttribute(cursor);
            attr.isValid())
          attrs.push_back(attr);
        else
          break;
      }
      std::string paramName;
      if (cursor.at(TokenKind::LocalName)) {
        paramName = stripSigil(cursor.spelling());
        cursor.advance();
      }
      paramTypes.push_back(paramType);
      paramNames.push_back(paramName);
      paramAttrs.push_back(std::move(attrs));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    expect(cursor, TokenKind::RParen, ")");
  }

  semir::TypeId functionType =
      Module.Types.addFunction(returnType, paramTypes, varArg);
  if (llvm::StringRef(name).starts_with("llvm."))
    validateIntrinsicSignature(functionType, name, nameIndex);
  semir::Function function;
  function.Name = Module.Names.add(name);
  function.Type = functionType;
  function.Link = linkage;
  function.Vis = visibility;
  function.CC = cc;
  function.IsDeclaration = !isDefinition;
  function.IsExternal = !isDefinition;
  function.ReturnAttributes = std::move(returnAttrs);
  {
    SourceLocation sourceLocation =
        Parsed.Tokens.getLocation(Parsed.Tree.getTokenIndex(node));
    LineCol lineCol = SourceManagerRef.getLineCol(sourceLocation);
    function.DebugLine = lineCol.line;
    function.DebugColumn = lineCol.column;
  }

  if (ImportedSymbols.contains(name)) {
    error(DiagnosticID::err_duplicate_definition, nameIndex, {name});
    return;
  }
  if (!FunctionNames.count(name)) {
    semir::FunctionId id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(function);
    FunctionNames[name] = id;
    info.ID = id;
  } else {
    info.ID = FunctionNames[name];
    semir::Function &existing = Module.Functions[info.ID.getRawEncoding()];
    if (existing.IsDeclaration && existing.IsExternal) {
      existing.Type = functionType;
      existing.Link = linkage;
      existing.Vis = visibility;
      existing.CC = cc;
      existing.IsDeclaration = !isDefinition;
      existing.IsExternal = !isDefinition;
      existing.Params.clear();
      existing.ParamNames.clear();
      existing.ParamAttributes.clear();
      existing.Blocks.clear();
    } else {
      error(DiagnosticID::err_duplicate_definition, nameIndex, {name});
    }
  }

  semir::Function &stored = Module.Functions[info.ID.getRawEncoding()];
  for (size_t i = 0; i != paramTypes.size(); ++i) {
    semir::ValueId value = Module.Values.add(
        semir::ValueKind::Argument, paramTypes[i], static_cast<uint32_t>(i));
    stored.Params.push_back(value);
    stored.ParamNames.push_back(Module.Names.add(paramNames[i]));
    stored.ParamAttributes.push_back(std::move(paramAttrs[i]));
    info.ParamNames.push_back(std::move(paramNames[i]));
  }

  // Function-level attributes and trailing syntax.
  while (!cursor.atEnd() && !(isDefinition && cursor.at(TokenKind::LBrace))) {
    if (cursor.atKeyword("fastmath") &&
        cursor.peek(1).Kind == TokenKind::LParen) {
      uint16_t flags = 0;
      parseFastMath(cursor, flags);
      stored.HasFastMathDefaults = true;
      stored.FastMathFlags = flags;
      continue;
    }
    if (cursor.at(TokenKind::AttrGroup) || cursor.at(TokenKind::String) ||
        (cursor.at(TokenKind::Identifier) &&
         isAttributeKeyword(cursor.spelling()))) {
      llvm::SmallVector<semir::AttributeId, 0> parsed;
      parseAttributes(cursor, parsed, isDefinition);
      stored.Attributes.append(parsed.begin(), parsed.end());
      continue;
    }
    if (cursor.atKeyword("section")) {
      cursor.advance();
      stored.Section = Module.Names.add(parseString(cursor));
      continue;
    }
    if (cursor.atKeyword("comdat")) {
      cursor.advance();
      if (cursor.at(TokenKind::LParen)) {
        cursor.advance();
        std::string comdat = stripSigil(cursor.spelling());
        cursor.advance();
        cursor.consume(TokenKind::RParen);
        stored.Comdat = Module.Names.add(comdat);
      } else {
        stored.Comdat = Module.Names.add(stripSigil(cursor.spelling()));
        cursor.advance();
      }
      continue;
    }
    if (cursor.atKeyword("gc")) {
      cursor.advance();
      if (cursor.at(TokenKind::String))
        stored.GC = Module.Names.add(unquote(cursor.spelling()));
      cursor.advance();
      continue;
    }
    if (cursor.atKeyword("prefix") || cursor.atKeyword("prologue")) {
      bool prefix = cursor.atKeyword("prefix");
      cursor.advance();
      auto constant = parseTypedConstant(cursor);
      if (prefix)
        stored.PrefixData = constant.second;
      else
        stored.PrologueData = constant.second;
      continue;
    }
    if (cursor.atKeyword("personality")) {
      cursor.advance();
      while (!cursor.atEnd() && !cursor.at(TokenKind::GlobalName) &&
             !cursor.at(TokenKind::LocalName))
        cursor.advance();
      if (!cursor.atEnd()) {
        stored.Personality = Module.Names.add(stripSigil(cursor.spelling()));
        cursor.advance();
      }
      continue;
    }
    cursor.advance();
  }

  bool strictFP = false;
  for (semir::AttributeId id : stored.Attributes)
    if (Module.Names.get(Module.Attributes.get(id).Name) == "strictfp")
      strictFP = true;
  if (strictFP && stored.HasFastMathDefaults) {
    error(DiagnosticID::err_conflicting_attributes, node,
          {"strictfp", "fastmath"});
    stored.HasFastMathDefaults = false;
    stored.FastMathFlags = 0;
  }

  if (isDefinition) {
    if (!cursor.at(TokenKind::LBrace)) {
      error(DiagnosticID::err_expected_token, cursor.getIndex(),
            {"{", cursor.spelling().str()});
      info.HasBody = false;
    } else {
      info.BodyOpen = cursor.getIndex();
      info.BodyEnd = Parsed.Tree.getEndTokenIndex(node);
      info.HasBody = true;
    }
  }

  if (hasAttribute(node, "c_export")) {
    if (!isDefinition)
      error(DiagnosticID::err_c_abi, node,
            {"#[c_export] requires a function definition"});
    else if (linkage == semir::Linkage::Internal ||
             linkage == semir::Linkage::Private)
      error(DiagnosticID::err_c_abi, node,
            {"#[c_export] requires external linkage"});
    else {
      std::string cname = getAttributeString(node, "c_export");
      if (cname.empty() || cname == "c_export")
        cname = Module.Names.get(stored.Name).str();
      if (!isValidCName(cname)) {
        error(DiagnosticID::err_c_abi, node,
              {"invalid C export name '" + cname + "'"});
      } else if (CLinkNames.count(cname)) {
        error(
            DiagnosticID::err_c_abi, node,
            {"C name '" + cname + "' is already used by " + CLinkNames[cname]});
      } else if (auto clash = CIdentifierNames.find(cname);
                 clash != CIdentifierNames.end()) {
        error(DiagnosticID::err_c_abi, node,
              {"C name '" + cname + "' is already used by " + clash->second});
      } else {
        CLinkNames[cname] = "another exported symbol";
        stored.HasCExport = true;
        if (cname != Module.Names.get(stored.Name))
          stored.CExportName = Module.Names.add(cname);
      }
    }
  }
  if (hasAttribute(node, "target")) {
    if (!isDefinition)
      error(DiagnosticID::err_target_attribute, node,
            {"#[target] is only allowed on function definitions"});
    else if (stored.HasCExport)
      error(DiagnosticID::err_target_attribute, node,
            {"#[target] cannot be combined with #[c_export]"});
    else {
      parseTargetAttribute(node, stored);
      validateTargetSettings(node, stored);
    }
  }
  llvm::StringRef targetTriple = Options.TargetTriple;
  for (semir::AttributeId attribute : stored.Attributes) {
    llvm::StringRef name =
        Module.Names.get(Module.Attributes.get(attribute).Name);
    auto checkTarget = [&](llvm::StringRef prefix, llvm::StringRef expected) {
      if (name.starts_with(prefix) && !targetTriple.starts_with(expected))
        error(DiagnosticID::err_target_attribute, node,
              {"attribute '" + name.str() + "' is not valid for target '" +
               targetTriple.str() + "'"});
    };
    checkTarget("aarch64_", "aarch64");
    checkTarget("x86_", "x86_64");
    checkTarget("riscv_", "riscv");
    checkTarget("amdgpu_", "amdgcn");
  }
  applyDefaultAttributes(stored);
  addTargetExtensionAttributes(stored);
}

void Sema::Impl::applyDefaultAttributes(semir::Function &function) {
  auto add = [&](llvm::StringRef name) {
    for (semir::AttributeId id : function.Attributes)
      if (Module.Names.get(Module.Attributes.get(id).Name) == name)
        return;
    semir::Attribute attr;
    attr.Kind = semir::AttributeKind::Enum;
    attr.Name = Module.Names.add(name);
    function.Attributes.push_back(Module.Attributes.add(attr));
  };
  auto find = [&](llvm::StringRef name) {
    for (semir::AttributeId id : function.Attributes)
      if (Module.Names.get(Module.Attributes.get(id).Name) == name)
        return true;
    return false;
  };
  auto addTo = [&](llvm::SmallVectorImpl<semir::AttributeId> &attrs,
                   llvm::StringRef name) {
    for (semir::AttributeId id : attrs)
      if (Module.Names.get(Module.Attributes.get(id).Name) == name)
        return;
    semir::Attribute attr;
    attr.Kind = semir::AttributeKind::Enum;
    attr.Name = Module.Names.add(name);
    attrs.push_back(Module.Attributes.add(attr));
  };
  bool noDefaults = find("no_default_attributes");
  bool mayUnwind = find("may_unwind");
  if (find("nounwind") && mayUnwind)
    Diagnostics.report(DiagnosticID::err_conflicting_attributes,
                       SourceLocation(), {"nounwind", "may_unwind"});
  auto hasAttributeName = [&](llvm::ArrayRef<semir::AttributeId> attrs,
                              llvm::StringRef name) {
    for (semir::AttributeId id : attrs)
      if (Module.Names.get(Module.Attributes.get(id).Name) == name)
        return true;
    return false;
  };
  if (hasAttributeName(function.ReturnAttributes, "noundef") &&
      hasAttributeName(function.ReturnAttributes, "maybe_undef"))
    Diagnostics.report(DiagnosticID::err_conflicting_attributes,
                       SourceLocation(), {"noundef", "maybe_undef"});
  for (llvm::ArrayRef<semir::AttributeId> attrs : function.ParamAttributes)
    if (hasAttributeName(attrs, "noundef") &&
        hasAttributeName(attrs, "maybe_undef"))
      Diagnostics.report(DiagnosticID::err_conflicting_attributes,
                         SourceLocation(), {"noundef", "maybe_undef"});
  if (Options.DefaultNounwind && !noDefaults && !mayUnwind)
    add("nounwind");
  if (Options.DefaultNoundef && !noDefaults) {
    bool maybeUndef = false;
    for (semir::AttributeId id : function.ReturnAttributes)
      if (Module.Names.get(Module.Attributes.get(id).Name) == "maybe_undef")
        maybeUndef = true;
    if (!maybeUndef)
      addTo(function.ReturnAttributes, "noundef");
    for (size_t i = 0; i != function.ParamAttributes.size(); ++i) {
      bool paramMaybeUndef = false;
      for (semir::AttributeId id : function.ParamAttributes[i])
        if (Module.Names.get(Module.Attributes.get(id).Name) == "maybe_undef")
          paramMaybeUndef = true;
      if (!paramMaybeUndef)
        addTo(function.ParamAttributes[i], "noundef");
    }
  }
  auto removePseudo = [&](llvm::SmallVectorImpl<semir::AttributeId> &attrs) {
    for (size_t i = 0; i != attrs.size();) {
      llvm::StringRef name =
          Module.Names.get(Module.Attributes.get(attrs[i]).Name);
      if (name == "may_unwind" || name == "maybe_undef" ||
          name == "no_default_attributes")
        attrs.erase(attrs.begin() + i);
      else
        ++i;
    }
  };
  removePseudo(function.Attributes);
  removePseudo(function.ReturnAttributes);
  for (auto &attrs : function.ParamAttributes)
    removePseudo(attrs);
}

void Sema::Impl::parseFunctionBody(FunctionInfo &info) {
  semir::Function &function = Module.Functions[info.ID.getRawEncoding()];
  NodeId item = info.Node;
  NamedValues.clear();
  NamedBlocks.clear();

  // Add argument names before instructions.
  for (size_t i = 0; i != info.ParamNames.size(); ++i) {
    if (!info.ParamNames[i].empty() && i < function.Params.size())
      NamedValues[info.ParamNames[i]] = function.Params[i];
  }

  // Pre-register blocks so forward branches and phi nodes resolve.
  for (NodeId child : Parsed.Tree.children(item)) {
    if (Parsed.Tree.getNodeKind(child) != NodeKind::BasicBlock)
      continue;
    TokenIndex labelIndex = Parsed.Tree.getTokenIndex(child);
    std::string label = stripSigil(Parsed.Tokens.getSpelling(labelIndex));
    semir::NameId name = Module.Names.add(label);
    semir::BlockId block = Module.Blocks.add(name, info.ID);
    function.Blocks.push_back(block);
    NamedBlocks[label] = block;
  }

  if (function.Blocks.empty()) {
    error(DiagnosticID::err_expected_token, item,
          {"basic block", "function body"});
    return;
  }

  for (NodeId child : Parsed.Tree.children(item)) {
    if (Parsed.Tree.getNodeKind(child) != NodeKind::BasicBlock)
      continue;
    TokenIndex labelIndex = Parsed.Tree.getTokenIndex(child);
    std::string label = stripSigil(Parsed.Tokens.getSpelling(labelIndex));
    auto blockIt = NamedBlocks.find(label);
    if (blockIt == NamedBlocks.end())
      continue;
    semir::BlockId block = blockIt->second;
    bool sawTerminator = false;
    for (NodeId instruction : Parsed.Tree.children(child)) {
      if (!isInstructionEnabled(instruction))
        continue;
      if (sawTerminator) {
        error(DiagnosticID::err_terminator_not_last, instruction);
        continue;
      }
      parseInstruction(instruction, info, block);
      if (isTerminatorNode(instruction))
        sawTerminator = true;
    }
    if (!sawTerminator) {
      error(DiagnosticID::err_expected_terminator, child, {label});
    }
  }
}

semir::TypeId Sema::Impl::parseType(Cursor &cursor, unsigned depth) {
  if (depth > 256) {
    error(DiagnosticID::err_unsupported, cursor.getIndex(),
          {"type nesting is too deep"});
    return Module.VoidType;
  }
  semir::TypeId base = parseTypeAtom(cursor, depth);
  bool functionTypeStart = cursor.at(TokenKind::LParen) &&
                           (cursor.peek(1).Kind == TokenKind::RParen ||
                            cursor.peek(1).Kind == TokenKind::Ellipsis ||
                            isTypeStart(cursor.peek(1)));
  if (functionTypeStart &&
      Module.Types.get(base).Kind != semir::TypeKind::Function) {
    cursor.advance();
    llvm::SmallVector<semir::TypeId, 0> params;
    bool varArg = false;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
      if (cursor.at(TokenKind::Ellipsis)) {
        varArg = true;
        cursor.advance();
        break;
      }
      params.push_back(parseType(cursor, depth + 1));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    cursor.consume(TokenKind::RParen);
    return Module.Types.addFunction(base, params, varArg);
  }
  return base;
}

semir::TypeId Sema::Impl::parseTypeAtom(Cursor &cursor, unsigned depth) {
  if (cursor.atEnd()) {
    error(DiagnosticID::err_unexpected_eof, cursor.getIndex());
    return Module.VoidType;
  }
  TokenIndex start = cursor.getIndex();
  if (cursor.at(TokenKind::LocalName)) {
    std::string name = stripSigil(cursor.spelling());
    cursor.advance();
    auto it = NamedTypes.find(name);
    if (it == NamedTypes.end()) {
      reportUnknownType(start, name);
      return Module.VoidType;
    }
    return it->second;
  }
  if (cursor.at(TokenKind::LBracket)) {
    cursor.advance();
    uint64_t count = 0;
    if (cursor.at(TokenKind::MetaName)) {
      std::string name = stripSigil(cursor.spelling());
      cursor.advance();
      if (auto value = getConstValue(name)) {
        const semir::Constant &constant = Module.Constants.get(*value);
        if (constant.Kind == semir::ConstantKind::Integer)
          count = Module.Constants.getInteger(*value).getZExtValue();
      }
    } else {
      cursor.spelling().getAsInteger(10, count);
      cursor.advance();
    }
    cursor.consumeKeyword("x");
    semir::TypeId element = parseType(cursor, depth + 1);
    expect(cursor, TokenKind::RBracket, "]");
    return Module.Types.addArray(element, count);
  }
  if (cursor.at(TokenKind::LBrace)) {
    cursor.advance();
    llvm::SmallVector<semir::TypeId, 0> fields;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
      fields.push_back(parseType(cursor, depth + 1));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    expect(cursor, TokenKind::RBrace, "}");
    return Module.Types.addStruct(fields, false, semir::NameId());
  }
  if (cursor.at(TokenKind::Less) && cursor.peek(1).Kind == TokenKind::LBrace) {
    cursor.advance(2);
    llvm::SmallVector<semir::TypeId, 0> fields;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
      fields.push_back(parseType(cursor, depth + 1));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    expect(cursor, TokenKind::RBrace, "}");
    expect(cursor, TokenKind::Greater, ">");
    return Module.Types.addStruct(fields, true, semir::NameId());
  }
  if (cursor.at(TokenKind::Less)) {
    cursor.advance();
    bool scalable = false;
    if (cursor.atKeyword("vscale")) {
      scalable = true;
      cursor.advance();
      cursor.consumeKeyword("x");
    }
    uint64_t count = 0;
    cursor.spelling().getAsInteger(10, count);
    cursor.advance();
    cursor.consumeKeyword("x");
    semir::TypeId element = parseType(cursor, depth + 1);
    expect(cursor, TokenKind::Greater, ">");
    return Module.Types.addVector(element, count, scalable);
  }
  if (cursor.at(TokenKind::Identifier)) {
    std::string word = cursor.spelling().str();
    cursor.advance();
    if (word == "void")
      return Module.VoidType;
    if (word == "label")
      return Module.LabelType;
    if (word == "token")
      return Module.TokenType;
    if (word == "metadata")
      return Module.MetadataType;
    if (isIntegerTypeName(word)) {
      uint64_t bits = 0;
      llvm::StringRef(word).drop_front().getAsInteger(10, bits);
      if (bits == 0 || bits > (1u << 23)) {
        error(DiagnosticID::err_invalid_type, start, {word});
        bits = 32;
      }
      return Module.Types.addInteger(static_cast<unsigned>(bits));
    }
    if (isFloatTypeName(word))
      return Module.Types.addFloat(getFloatKind(word));
    if (word == "ptr") {
      unsigned addressSpace = 0;
      if (cursor.atKeyword("addrspace")) {
        cursor.advance();
        if (cursor.consume(TokenKind::LParen)) {
          uint64_t value = 0;
          cursor.spelling().getAsInteger(10, value);
          addressSpace = static_cast<unsigned>(value);
          cursor.advance();
          cursor.consume(TokenKind::RParen);
        }
      }
      return Module.Types.addPointer(Module.VoidType, addressSpace);
    }
    if (word == "str" || word == "list") {
      semir::Type type;
      type.Kind = semir::TypeKind::TargetExt;
      type.Data0 = Module.Names.add(word).getRawEncoding();
      return Module.Types.add(type);
    }
    if (word == "target") {
      if (cursor.consume(TokenKind::LParen)) {
        semir::NameId name = Module.Names.add(parseString(cursor));
        cursor.consume(TokenKind::RParen);
        semir::Type type;
        type.Kind = semir::TypeKind::TargetExt;
        type.Data0 = name.getRawEncoding();
        return Module.Types.add(type);
      }
    }
    auto binding = TypeBindings.find(word);
    if (binding != TypeBindings.end())
      return binding->second;
    error(DiagnosticID::err_unknown_type, start, {word});
    return Module.VoidType;
  }
  error(DiagnosticID::err_expected_type, start);
  cursor.advance();
  return Module.VoidType;
}

semir::ConstantId Sema::Impl::parseIntegerConstant(semir::TypeId type,
                                                   llvm::StringRef spelling) {
  const semir::Type &typeRecord = Module.Types.get(type);
  unsigned bits =
      typeRecord.Kind == semir::TypeKind::Integer ? typeRecord.Data0 : 64;
  bool negative = false;
  if (spelling.starts_with("-")) {
    negative = true;
    spelling = spelling.drop_front();
  } else if (spelling.starts_with("+")) {
    spelling = spelling.drop_front();
  }
  unsigned radix = 10;
  if (spelling.starts_with("u0x") || spelling.starts_with("s0x")) {
    spelling = spelling.drop_front(3);
    radix = 16;
  } else if (spelling.starts_with("0x") || spelling.starts_with("0X")) {
    spelling = spelling.drop_front(2);
    radix = 16;
  }
  llvm::APInt value(bits, spelling, radix);
  if (negative)
    value = -value;
  if (value.getActiveBits() > bits && !negative) {
    llvm::SmallString<32> valueText;
    value.toString(valueText, 10, false);
    llvm::SmallVector<std::string, 2> rangeArgs;
    rangeArgs.push_back(valueText.str().str());
    rangeArgs.push_back(std::to_string(bits));
    error(DiagnosticID::err_integer_range, DiagnosticToken, rangeArgs);
  }
  return Module.Constants.addInteger(type, value);
}

semir::ConstantId Sema::Impl::parseFloatConstant(semir::TypeId type,
                                                 llvm::StringRef spelling) {
  const semir::Type &typeRecord = Module.Types.get(type);
  semir::FloatKind kind = semir::FloatKind::Double;
  if (typeRecord.Kind == semir::TypeKind::Float)
    kind = static_cast<semir::FloatKind>(typeRecord.Data0);
  const llvm::fltSemantics &semantics = getFloatSemantics(kind);
  llvm::APFloat value(semantics);
  if (spelling.starts_with("0x") && spelling.size() > 2 &&
      llvm::all_of(spelling.drop_front(2),
                   [](char c) { return llvm::isHexDigit(c); })) {
    unsigned bits = llvm::APFloat::semanticsSizeInBits(semantics);
    llvm::APInt pattern(bits, spelling.drop_front(2), 16);
    value = llvm::APFloat(semantics, pattern);
  } else {
    llvm::Expected<llvm::APFloat::opStatus> status =
        value.convertFromString(spelling, llvm::APFloat::rmNearestTiesToEven);
    if (!status) {
      error(DiagnosticID::err_invalid_float, DiagnosticToken, {spelling.str()});
      llvm::consumeError(status.takeError());
      value = llvm::APFloat::getZero(semantics);
    }
  }
  return Module.Constants.addFloat(type, value);
}

std::pair<semir::TypeId, semir::ConstantId>
Sema::Impl::parseTypedConstant(Cursor &cursor, unsigned depth) {
  semir::TypeId type = parseType(cursor, depth);
  semir::ConstantId constant = parseConstant(type, cursor, depth);
  return {type, constant};
}

semir::ConstantId Sema::Impl::parseConstant(semir::TypeId type, Cursor &cursor,
                                            unsigned depth) {
  if (depth > 256) {
    error(DiagnosticID::err_unsupported, cursor.getIndex(),
          {"constant nesting is too deep"});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
  }
  if (cursor.atEnd()) {
    error(DiagnosticID::err_unexpected_eof, cursor.getIndex());
    return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
  }

  TokenIndex start = cursor.getIndex();
  DiagnosticToken = start;
  if (cursor.at(TokenKind::MetaName)) {
    std::string name = stripSigil(cursor.spelling());
    cursor.advance();
    if (auto value = getConstValue(name))
      return *value;
    error(DiagnosticID::err_unknown_symbol, start, {name});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
  }
  if (cursor.at(TokenKind::Integer) || cursor.at(TokenKind::Minus) ||
      cursor.at(TokenKind::Plus)) {
    std::string spelling = cursor.spelling().str();
    if (cursor.at(TokenKind::Minus) || cursor.at(TokenKind::Plus)) {
      cursor.advance();
      spelling += cursor.spelling().str();
      cursor.advance();
    } else {
      cursor.advance();
    }
    if (Module.Types.get(type).Kind == semir::TypeKind::Float)
      return parseFloatConstant(type, spelling);
    return parseIntegerConstant(type, spelling);
  }
  if (cursor.at(TokenKind::Float)) {
    std::string spelling = cursor.spelling().str();
    cursor.advance();
    return parseFloatConstant(type, spelling);
  }
  if (cursor.at(TokenKind::CString) || cursor.at(TokenKind::String)) {
    std::string value = unquote(cursor.spelling());
    cursor.advance();
    semir::TypeId stringType = type;
    if (Module.Types.get(type).Kind != semir::TypeKind::Array) {
      semir::TypeId i8 = Module.Types.addInteger(8);
      stringType = Module.Types.addArray(i8, value.size() + 1);
    }
    return Module.Constants.addString(stringType, value);
  }
  if (cursor.atKeyword("zeroinitializer")) {
    cursor.advance();
    return Module.Constants.addSimple(semir::ConstantKind::Zero, type);
  }
  if (cursor.atKeyword("undef")) {
    cursor.advance();
    return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
  }
  if (cursor.atKeyword("poison")) {
    cursor.advance();
    return Module.Constants.addSimple(semir::ConstantKind::Poison, type);
  }
  if (cursor.atKeyword("null")) {
    cursor.advance();
    return Module.Constants.addSimple(semir::ConstantKind::Null, type);
  }
  if (cursor.atKeyword("true") || cursor.atKeyword("false")) {
    bool value = cursor.atKeyword("true");
    cursor.advance();
    llvm::APInt intValue(Module.Types.get(type).Kind == semir::TypeKind::Integer
                             ? Module.Types.get(type).Data0
                             : 1,
                         value ? 1 : 0);
    return Module.Constants.addInteger(type, intValue);
  }
  if (cursor.at(TokenKind::GlobalName)) {
    std::string name = stripSigil(cursor.spelling());
    cursor.advance();
    auto fit = FunctionNames.find(name);
    if (fit != FunctionNames.end())
      return Module.Constants.addFunction(type, fit->second);
    auto git = GlobalNames.find(name);
    if (git != GlobalNames.end())
      return Module.Constants.addGlobal(type, git->second);
    error(DiagnosticID::err_unknown_symbol, start, {name});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
  }
  if (cursor.atKeyword("blockaddress")) {
    cursor.advance();
    expect(cursor, TokenKind::LParen, "(");
    std::string functionName;
    if (cursor.at(TokenKind::GlobalName)) {
      functionName = stripSigil(cursor.spelling());
      cursor.advance();
    }
    cursor.consume(TokenKind::Comma);
    std::string blockName;
    if (cursor.at(TokenKind::LocalName)) {
      blockName = stripSigil(cursor.spelling());
      cursor.advance();
    }
    expect(cursor, TokenKind::RParen, ")");
    semir::Constant constant;
    constant.Kind = semir::ConstantKind::BlockAddress;
    constant.Type = type;
    constant.Data0 = Module.Names.add(functionName).getRawEncoding();
    constant.Data1 = Module.Names.add(blockName).getRawEncoding();
    uint32_t id = static_cast<uint32_t>(Module.Constants.size());
    (void)id;
    // ConstantStore has no dedicated blockaddress constructor; use Expr with
    // the reserved opcode 0 and encoded names.
    llvm::SmallVector<semir::ConstantId, 0> none;
    semir::ConstantId result = Module.Constants.addExpr(type, 0, none);
    semir::Constant &stored = Module.Constants.get(result);
    stored.Kind = semir::ConstantKind::BlockAddress;
    stored.Data0 = constant.Data0;
    stored.Data1 = constant.Data1;
    return result;
  }
  if (cursor.at(TokenKind::LBracket) || cursor.at(TokenKind::LBrace) ||
      cursor.at(TokenKind::Less)) {
    return parseAggregateConstant(type, cursor, depth).second;
  }
  if (cursor.at(TokenKind::Identifier)) {
    // Constant expressions: opcode ( operands ).
    semir::Opcode opcode = parseOpcode(cursor.spelling());
    if (opcode != semir::Opcode::Unreachable ||
        cursor.spelling() == "unreachable") {
      std::string name = cursor.spelling().str();
      cursor.advance();
      if (cursor.consume(TokenKind::LParen)) {
        llvm::SmallVector<semir::ConstantId, 0> operands;
        while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
          semir::TypeId operandType = parseType(cursor, depth + 1);
          operands.push_back(parseConstant(operandType, cursor, depth + 1));
          if (!cursor.consume(TokenKind::Comma))
            break;
        }
        expect(cursor, TokenKind::RParen, ")");
        return Module.Constants.addExpr(type, static_cast<unsigned>(opcode),
                                        operands);
      }
      error(DiagnosticID::err_invalid_constant, start,
            {"unknown constant '" + name + "'"});
      return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
    }
  }

  error(DiagnosticID::err_invalid_constant, start,
        {"unexpected token '" + cursor.spelling().str() + "'"});
  cursor.advance();
  return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
}

std::pair<semir::TypeId, semir::ConstantId>
Sema::Impl::parseAggregateConstant(semir::TypeId expected, Cursor &cursor,
                                   unsigned depth) {
  TokenKind opener = cursor.peek().Kind;
  TokenKind closer = opener == TokenKind::LBracket ? TokenKind::RBracket
                     : opener == TokenKind::LBrace ? TokenKind::RBrace
                                                   : TokenKind::Greater;
  bool packed = false;
  if (opener == TokenKind::Less && cursor.peek(1).Kind == TokenKind::LBrace) {
    packed = true;
    cursor.advance(2);
    opener = TokenKind::LBrace;
  } else {
    cursor.advance();
  }
  (void)packed;

  llvm::SmallVector<semir::TypeId, 0> elementTypes;
  if (Module.Types.get(expected).Kind == semir::TypeKind::Array ||
      Module.Types.get(expected).Kind == semir::TypeKind::Vector) {
    semir::TypeId element(Module.Types.get(expected).Data0);
    uint64_t count = Module.Types.get(expected).Data1;
    for (uint64_t i = 0; i != count; ++i)
      elementTypes.push_back(element);
  } else if (Module.Types.get(expected).Kind == semir::TypeKind::Struct) {
    const semir::Type &record = Module.Types.get(expected);
    llvm::ArrayRef<semir::TypeId> fields =
        Module.Types.getTypeList(record.Data0, record.Data1);
    elementTypes.append(fields.begin(), fields.end());
  }

  llvm::SmallVector<semir::ConstantId, 0> elements;
  size_t index = 0;
  while (!cursor.atEnd() && !cursor.at(closer)) {
    semir::TypeId elementType;
    semir::ConstantId element;
    if (isTypeStart(cursor.peek()) && !cursor.at(TokenKind::CString)) {
      auto typed = parseTypedConstant(cursor, depth + 1);
      elementType = typed.first;
      element = typed.second;
    } else {
      elementType =
          index < elementTypes.size() ? elementTypes[index] : Module.VoidType;
      element = parseConstant(elementType, cursor, depth + 1);
    }
    if (elementType.isValid())
      elements.push_back(element);
    ++index;
    if (!cursor.consume(TokenKind::Comma))
      break;
  }
  expect(cursor, closer, closer == TokenKind::RBracket ? "]" : "}");

  semir::TypeId resultType = expected;
  if (Module.Types.get(expected).Kind != semir::TypeKind::Array &&
      Module.Types.get(expected).Kind != semir::TypeKind::Vector &&
      Module.Types.get(expected).Kind != semir::TypeKind::Struct) {
    if (opener == TokenKind::LBracket) {
      semir::TypeId element =
          elements.empty()
              ? Module.VoidType
              : semir::TypeId(
                    Module.Types.get(Module.Constants.get(elements[0]).Type)
                        .Data0);
      if (!element.isValid() || element.getRawEncoding() == 0)
        element = Module.Types.addInteger(32);
      resultType = Module.Types.addArray(element, elements.size());
    } else if (opener == TokenKind::LBrace) {
      llvm::SmallVector<semir::TypeId, 0> fields;
      for (semir::ConstantId element : elements)
        fields.push_back(Module.Constants.get(element).Type);
      resultType = Module.Types.addStruct(fields, packed, semir::NameId());
    } else {
      semir::TypeId element = elements.empty()
                                  ? Module.Types.addInteger(32)
                                  : Module.Constants.get(elements[0]).Type;
      resultType = Module.Types.addVector(element, elements.size(), false);
    }
  }

  semir::ConstantKind kind =
      opener == TokenKind::LBrace ? semir::ConstantKind::Struct
      : opener == TokenKind::Less ? semir::ConstantKind::Vector
                                  : semir::ConstantKind::Array;
  if (Module.Types.get(resultType).Kind == semir::TypeKind::Vector)
    kind = semir::ConstantKind::Vector;
  return {resultType,
          Module.Constants.addAggregate(kind, resultType, elements)};
}

semir::ValueId Sema::Impl::makeConstantValue(semir::TypeId type,
                                             semir::ConstantId constant) {
  return Module.Values.add(semir::ValueKind::Constant, type,
                           constant.getRawEncoding());
}

semir::ValueId Sema::Impl::makeBlockValue(semir::BlockId block) {
  return Module.Values.add(semir::ValueKind::BasicBlock, Module.LabelType,
                           block.getRawEncoding());
}

semir::ValueId Sema::Impl::lookupValue(llvm::StringRef name, TokenIndex index,
                                       semir::TypeId expected) {
  auto it = NamedValues.find(name);
  if (it != NamedValues.end())
    return it->second;
  auto blockIt = NamedBlocks.find(name);
  if (blockIt != NamedBlocks.end())
    return makeBlockValue(blockIt->second);
  error(DiagnosticID::err_unknown_symbol, index, {name.str()});
  (void)expected;
  return makeConstantValue(expected, Module.Constants.addSimple(
                                         semir::ConstantKind::Undef, expected));
}

semir::ValueId Sema::Impl::lookupGlobal(llvm::StringRef name, TokenIndex index,
                                        semir::TypeId expected) {
  auto fit = FunctionNames.find(name);
  if (fit != FunctionNames.end()) {
    semir::Function &function = Module.Functions[fit->second.getRawEncoding()];
    return makeConstantValue(function.Type, Module.Constants.addFunction(
                                                function.Type, fit->second));
  }
  auto git = GlobalNames.find(name);
  if (git != GlobalNames.end()) {
    semir::Global &global = Module.Globals[git->second.getRawEncoding()];
    return makeConstantValue(
        global.Type, Module.Constants.addGlobal(global.Type, git->second));
  }
  error(DiagnosticID::err_unknown_symbol, index, {name.str()});
  return makeConstantValue(expected, Module.Constants.addSimple(
                                         semir::ConstantKind::Undef, expected));
}

semir::ValueId Sema::Impl::parseValue(semir::TypeId type, Cursor &cursor,
                                      unsigned depth) {
  if (cursor.atEnd()) {
    error(DiagnosticID::err_unexpected_eof, cursor.getIndex());
    return makeConstantValue(
        type, Module.Constants.addSimple(semir::ConstantKind::Undef, type));
  }
  TokenIndex start = cursor.getIndex();
  if (cursor.at(TokenKind::MetaName)) {
    std::string name = stripSigil(cursor.spelling());
    cursor.advance();
    if (auto value = getConstValue(name))
      return makeConstantValue(type, *value);
    error(DiagnosticID::err_unknown_symbol, start, {name});
    return makeConstantValue(
        type, Module.Constants.addSimple(semir::ConstantKind::Undef, type));
  }
  if (cursor.at(TokenKind::LocalName)) {
    std::string name = stripSigil(cursor.spelling());
    cursor.advance();
    return lookupValue(name, start, type);
  }
  if (cursor.at(TokenKind::GlobalName)) {
    std::string name = stripSigil(cursor.spelling());
    cursor.advance();
    return lookupGlobal(name, start, type);
  }
  semir::ConstantId constant = parseConstant(type, cursor, depth);
  return makeConstantValue(Module.Constants.get(constant).Type, constant);
}

std::pair<semir::TypeId, semir::ValueId>
Sema::Impl::parseTypedValue(Cursor &cursor, unsigned depth) {
  semir::TypeId type = parseType(cursor, depth);
  semir::ValueId value = parseValue(type, cursor, depth);
  return {type, value};
}

semir::Opcode Sema::Impl::parseOpcode(llvm::StringRef spelling) const {
  return llvm::StringSwitch<semir::Opcode>(spelling)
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
      .Default(semir::Opcode::Unreachable);
}

uint16_t Sema::Impl::parseInstructionFlags(Cursor &cursor) {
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

uint16_t Sema::Impl::parseAtomicOrdering(Cursor &cursor) {
  uint16_t ordering = 7; // seq_cst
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

uint32_t Sema::Impl::parseSyncScope(Cursor &cursor) {
  if (!cursor.atKeyword("syncscope"))
    return semir::NameId::Invalid;
  cursor.advance();
  if (!cursor.consume(TokenKind::LParen))
    return semir::NameId::Invalid;
  std::string name;
  if (cursor.at(TokenKind::String))
    name = unquote(cursor.spelling());
  cursor.advance();
  cursor.consume(TokenKind::RParen);
  if (name.empty())
    return semir::NameId::Invalid;
  return Module.Names.add(name).getRawEncoding();
}

bool Sema::Impl::parseFastMathFlags(Cursor &cursor, uint16_t &flags) {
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

bool Sema::Impl::parseFastMath(Cursor &cursor, uint16_t &flags) {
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
    if (flags != previous)
      any = true;
    cursor.advance();
  }
  return any;
}

void Sema::Impl::prepareFastMathDefault() {
  bool seen = false;
  for (NodeId item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(item) != NodeKind::ModuleItem)
      continue;
    Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(item),
                  Parsed.Tree.getEndTokenIndex(item));
    if (!cursor.consumeKeyword("fastmath_default"))
      continue;
    if (seen) {
      error(DiagnosticID::err_duplicate_attribute, item, {"fastmath_default"});
      continue;
    }
    seen = true;
    if (item != Parsed.Items.front())
      error(DiagnosticID::err_invalid_attribute, item,
            {"fastmath_default must appear before other items"});
    if (!cursor.consume(TokenKind::LParen)) {
      error(DiagnosticID::err_expected_token, cursor.getIndex(),
            {"(", cursor.spelling().str()});
      continue;
    }
    uint16_t flags = 0;
    bool any = parseFastMathFlags(cursor, flags);
    if (!any)
      error(DiagnosticID::err_invalid_attribute, item,
            {"fastmath_default requires at least one flag or 'none'"});
    cursor.consume(TokenKind::RParen);
    FileFastMathSeen = true;
    FileFastMathFlags = flags;
  }
}

llvm::StringRef Sema::Impl::parseGlobalName(Cursor &cursor) {
  if (!cursor.at(TokenKind::GlobalName)) {
    error(DiagnosticID::err_expected_global, cursor.getIndex());
    return {};
  }
  std::string name = stripSigil(cursor.spelling());
  cursor.advance();
  return Module.Names.get(Module.Names.add(name));
}

llvm::StringRef Sema::Impl::parseLocalName(Cursor &cursor) {
  if (!cursor.at(TokenKind::LocalName)) {
    error(DiagnosticID::err_expected_local, cursor.getIndex());
    return {};
  }
  std::string name = stripSigil(cursor.spelling());
  cursor.advance();
  return Module.Names.get(Module.Names.add(name));
}

std::string Sema::Impl::parseString(Cursor &cursor) {
  if (!cursor.at(TokenKind::String) && !cursor.at(TokenKind::CString)) {
    error(DiagnosticID::err_expected_token, cursor.getIndex(),
          {"string", cursor.spelling().str()});
    return {};
  }
  std::string value = unquote(cursor.spelling());
  cursor.advance();
  return value;
}

void Sema::Impl::parseInstruction(NodeId node, const FunctionInfo &info,
                                  semir::BlockId block) {
  Cursor cursor(Parsed.Tokens, Parsed.Tree.getTokenIndex(node),
                Parsed.Tree.getEndTokenIndex(node));
  semir::Function &function = Module.Functions[info.ID.getRawEncoding()];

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
  for (semir::AttributeId id : function.Attributes)
    if (Module.Names.get(Module.Attributes.get(id).Name) == "strictfp")
      strictFP = true;
  bool inheritFastMath =
      function.HasFastMathDefaults || FileFastMathSeen || strictFP;
  uint16_t inheritedFastMath = strictFP ? 0
                               : function.HasFastMathDefaults
                                   ? function.FastMathFlags
                                   : FileFastMathFlags;

  if (cursor.atEnd()) {
    error(DiagnosticID::err_invalid_instruction, node, {"missing opcode"});
    return;
  }
  std::string opcodeName = cursor.spelling().str();
  cursor.advance();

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
      error(DiagnosticID::err_conflicting_attributes, node,
            {"strictfp", "fastmath"});
      effectiveFastMath = 0;
      explicitFastMath = true;
    }
    if (explicitFastMath)
      flags |= FlagExplicitFastMath;
    semir::InstId inst = Module.Insts.add(kind, type, operands, node, flags);
    Module.Insts.getExtra(inst).FastMathFlags = effectiveFastMath | extraFlags;
    if (node.isValid()) {
      uint32_t endToken = Parsed.Tree.getEndTokenIndex(node).getRawEncoding();
      for (uint32_t i = cursor.getIndex().getRawEncoding(); i + 2 <= endToken;
           ++i) {
        if (!Parsed.Tokens.getToken(TokenIndex(i)).is(TokenKind::Comma) ||
            !Parsed.Tokens.getToken(TokenIndex(i + 1))
                 .is(TokenKind::MetadataName) ||
            !Parsed.Tokens.getToken(TokenIndex(i + 2))
                 .is(TokenKind::MetadataName))
          continue;
        llvm::StringRef kindName =
            Parsed.Tokens.getSpelling(TokenIndex(i + 1)).drop_front();
        std::string metadataName =
            Parsed.Tokens.getSpelling(TokenIndex(i + 2)).str();
        auto found = MetadataDefs.find(metadataName);
        if (found != MetadataDefs.end())
          Module.Insts.addMetadataAttachment(
              inst, {found->second, Module.Names.add(kindName)});
        i += 2;
      }
    }
    if (node.isValid()) {
      SourceLocation sourceLocation =
          Parsed.Tokens.getLocation(Parsed.Tree.getTokenIndex(node));
      LineCol lineCol = SourceManagerRef.getLineCol(sourceLocation);
      Module.InstDebugLocs.resize(Module.Insts.size());
      Module.InstDebugLocs[inst.getRawEncoding()] = {lineCol.line,
                                                     lineCol.column};
    }
    Module.Blocks.addInstruction(block, inst);
    if (type.isValid() &&
        Module.Types.get(type).Kind != semir::TypeKind::Void) {
      semir::ValueId value = Module.Values.add(semir::ValueKind::Instruction,
                                               type, inst.getRawEncoding());
      if (!resultName.empty())
        NamedValues[resultName] = value;
      return std::make_pair(inst, value);
    }
    if (!resultName.empty() &&
        Module.Types.get(type).Kind == semir::TypeKind::Void)
      error(DiagnosticID::err_invalid_instruction, node,
            {"a void instruction cannot produce a value"});
    return std::make_pair(inst, semir::ValueId());
  };

  if (opcodeName == "ret") {
    llvm::SmallVector<semir::ValueId, 0> operands;
    if (!cursor.atKeyword("void")) {
      operands.push_back(parseTypedValue(cursor).second);
    } else {
      cursor.advance();
    }
    add(semir::Opcode::Ret, Module.VoidType, operands);
    return;
  }
  if (opcodeName == "br") {
    llvm::SmallVector<semir::ValueId, 0> operands;
    bool conditional = false;
    if (cursor.atKeyword("label")) {
      cursor.advance();
      operands.push_back(parseValue(Module.LabelType, cursor));
    } else {
      conditional = true;
      semir::TypeId conditionType = parseType(cursor);
      operands.push_back(parseValue(conditionType, cursor));
      cursor.consume(TokenKind::Comma);
      cursor.consumeKeyword("label");
      operands.push_back(parseValue(Module.LabelType, cursor));
      cursor.consume(TokenKind::Comma);
      cursor.consumeKeyword("label");
      operands.push_back(parseValue(Module.LabelType, cursor));
    }
    auto [inst, value] = add(semir::Opcode::Br, Module.VoidType, operands);
    Module.Insts.getExtra(inst).Extra0 = conditional ? 1 : 0;
    (void)value;
    return;
  }
  if (opcodeName == "switch") {
    llvm::SmallVector<semir::ValueId, 0> operands;
    semir::TypeId conditionType = parseType(cursor);
    operands.push_back(parseValue(conditionType, cursor));
    cursor.consume(TokenKind::Comma);
    cursor.consumeKeyword("label");
    operands.push_back(parseValue(Module.LabelType, cursor));
    uint32_t caseCount = 0;
    if (cursor.consume(TokenKind::LBracket)) {
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
        semir::TypeId caseType = parseType(cursor);
        operands.push_back(parseValue(caseType, cursor));
        cursor.consume(TokenKind::Comma);
        cursor.consumeKeyword("label");
        operands.push_back(parseValue(Module.LabelType, cursor));
        ++caseCount;
      }
      cursor.consume(TokenKind::RBracket);
    }
    auto [inst, value] = add(semir::Opcode::Switch, Module.VoidType, operands);
    Module.Insts.getExtra(inst).Extra0 = caseCount;
    (void)value;
    return;
  }
  if (opcodeName == "unreachable") {
    add(semir::Opcode::Unreachable, Module.VoidType, {});
    return;
  }
  if (opcodeName == "indirectbr") {
    semir::TypeId pointerType = parseType(cursor);
    llvm::SmallVector<semir::ValueId, 0> operands;
    operands.push_back(parseValue(pointerType, cursor));
    if (cursor.consume(TokenKind::Comma) &&
        cursor.consume(TokenKind::LBracket)) {
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
        if (cursor.atKeyword("label"))
          cursor.advance();
        operands.push_back(parseValue(Module.LabelType, cursor));
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(TokenKind::RBracket);
    }
    add(semir::Opcode::IndirectBr, Module.VoidType, operands);
    return;
  }
  if (opcodeName == "va_arg") {
    semir::TypeId pointerType = parseType(cursor);
    semir::ValueId pointer = parseValue(pointerType, cursor);
    cursor.consume(TokenKind::Comma);
    semir::TypeId resultType = parseType(cursor);
    add(semir::Opcode::VAArg, resultType, {pointer});
    return;
  }
  if (opcodeName == "catchswitch") {
    cursor.consumeKeyword("within");
    bool hasParent = !cursor.atKeyword("none");
    semir::ValueId parent;
    if (hasParent)
      parent = parseValue(Module.TokenType, cursor);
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
        operands.push_back(parseValue(Module.LabelType, cursor));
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
      operands.push_back(parseValue(Module.LabelType, cursor));
    auto added = add(semir::Opcode::CatchSwitch, Module.TokenType, operands);
    semir::InstExtra &extra = Module.Insts.getExtra(added.first);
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
      parent = parseValue(Module.TokenType, cursor);
    else
      cursor.advance();
    llvm::SmallVector<semir::ValueId, 0> operands;
    if (hasParent)
      operands.push_back(parent);
    if (cursor.consume(TokenKind::LBracket)) {
      while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
        auto argument = parseTypedValue(cursor);
        operands.push_back(argument.second);
        if (!cursor.consume(TokenKind::Comma))
          break;
      }
      cursor.consume(TokenKind::RBracket);
    }
    auto added = add(opcodeName == "catchpad" ? semir::Opcode::CatchPad
                                              : semir::Opcode::CleanupPad,
                     Module.TokenType, operands);
    Module.Insts.getExtra(added.first).Extra0 = hasParent ? 1 : 0;
    return;
  }
  if (opcodeName == "catchret") {
    cursor.consumeKeyword("from");
    semir::ValueId pad = parseValue(Module.TokenType, cursor);
    cursor.consumeKeyword("to");
    cursor.consumeKeyword("label");
    semir::ValueId destination = parseValue(Module.LabelType, cursor);
    add(semir::Opcode::CatchRet, Module.VoidType, {pad, destination});
    return;
  }
  if (opcodeName == "cleanupret") {
    cursor.consumeKeyword("from");
    semir::ValueId pad = parseValue(Module.TokenType, cursor);
    cursor.consumeKeyword("unwind");
    bool hasUnwind = cursor.consumeKeyword("label");
    if (!hasUnwind) {
      if (cursor.consumeKeyword("to"))
        cursor.consumeKeyword("caller");
    }
    llvm::SmallVector<semir::ValueId, 0> operands = {pad};
    if (hasUnwind)
      operands.push_back(parseValue(Module.LabelType, cursor));
    auto added = add(semir::Opcode::CleanupRet, Module.VoidType, operands);
    Module.Insts.getExtra(added.first).Extra0 = hasUnwind ? 1 : 0;
    return;
  }

  if (opcodeName == "resume") {
    llvm::SmallVector<semir::ValueId, 0> operands;
    operands.push_back(parseTypedValue(cursor).second);
    add(semir::Opcode::Resume, Module.VoidType, operands);
    return;
  }
  if (opcodeName == "landingpad") {
    semir::TypeId type = parseType(cursor);
    bool cleanup = false;
    if (cursor.atKeyword("cleanup")) {
      cleanup = true;
      cursor.advance();
    }
    auto added = add(semir::Opcode::LandingPad, type, {});
    Module.Insts.getExtra(added.first).Extra0 = cleanup ? 1 : 0;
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
    semir::TypeId operandType = parseType(cursor);
    semir::ValueId lhs = parseValue(operandType, cursor);
    cursor.consume(TokenKind::Comma);
    semir::ValueId rhs = parseValue(operandType, cursor);
    semir::TypeId resultType = Module.Types.addInteger(1);
    auto [inst, value] =
        add(opcodeName == "icmp" ? semir::Opcode::ICmp : semir::Opcode::FCmp,
            resultType, {lhs, rhs}, flags);
    Module.Insts.getExtra(inst).Predicate =
        static_cast<uint16_t>(getPredicate(predicateName));
    (void)value;
    return;
  }

  if (opcodeName == "alloca") {
    uint16_t flags = parseInstructionFlags(cursor);
    semir::TypeId allocatedType = parseType(cursor);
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
        auto typed = parseTypedValue(cursor);
        operands.push_back(typed.second);
      }
    }
    semir::TypeId pointer = Module.Types.addPointer(allocatedType, 0);
    auto [inst, value] = add(semir::Opcode::Alloca, pointer, operands, flags);
    Module.Insts.getExtra(inst).Extra0 = allocatedType.getRawEncoding();
    Module.Insts.getExtra(inst).Alignment = extraAlignment;
    (void)value;
    return;
  }
  if (opcodeName == "fence") {
    uint32_t scope = parseSyncScope(cursor);
    uint16_t ordering = parseAtomicOrdering(cursor);
    auto added = add(semir::Opcode::Fence, Module.VoidType, {});
    Module.Insts.getExtra(added.first).Predicate = ordering;
    Module.Insts.getExtra(added.first).Extra1 = scope;
    return;
  }
  if (opcodeName == "atomicrmw") {
    uint16_t flags = parseInstructionFlags(cursor);
    uint32_t operation = atomicOperation(cursor.spelling());
    cursor.advance();
    semir::TypeId pointerType = parseType(cursor);
    semir::ValueId pointer = parseValue(pointerType, cursor);
    cursor.consume(TokenKind::Comma);
    auto value = parseTypedValue(cursor);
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
    semir::InstExtra &extra = Module.Insts.getExtra(added.first);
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
    semir::TypeId pointerType = parseType(cursor);
    semir::ValueId pointer = parseValue(pointerType, cursor);
    cursor.consume(TokenKind::Comma);
    auto compare = parseTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto replacement = parseTypedValue(cursor);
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
    semir::TypeId resultType = Module.Types.addStruct(
        {compare.first, Module.Types.addInteger(1)}, false, semir::NameId());
    if (weak)
      flags |= 1 << 9;
    auto added = add(semir::Opcode::CmpXchg, resultType,
                     {pointer, compare.second, replacement.second}, flags);
    semir::InstExtra &extra = Module.Insts.getExtra(added.first);
    extra.Predicate = success;
    extra.Extra0 = failure;
    extra.Extra1 = weak ? 1 : 0;
    extra.Extra2 = scope;
    extra.Alignment = alignment;
    return;
  }

  if (opcodeName == "load") {
    uint16_t flags = parseInstructionFlags(cursor);
    semir::TypeId resultType = parseType(cursor);
    cursor.consume(TokenKind::Comma);
    semir::TypeId pointerType = parseType(cursor);
    semir::ValueId pointer = parseValue(pointerType, cursor);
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
    Module.Insts.getExtra(inst).Alignment = alignment;
    Module.Insts.getExtra(inst).Predicate = ordering;
    Module.Insts.getExtra(inst).Extra1 = scope;
    (void)value;
    return;
  }
  if (opcodeName == "store") {
    uint16_t flags = parseInstructionFlags(cursor);
    auto typed = parseTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    semir::TypeId pointerType = parseType(cursor);
    semir::ValueId pointer = parseValue(pointerType, cursor);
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
    auto [inst, value] = add(semir::Opcode::Store, Module.VoidType,
                             {typed.second, pointer}, flags);
    Module.Insts.getExtra(inst).Alignment = alignment;
    Module.Insts.getExtra(inst).Predicate = ordering;
    Module.Insts.getExtra(inst).Extra1 = scope;
    (void)value;
    return;
  }
  if (opcodeName == "getelementptr") {
    uint16_t flags = parseInstructionFlags(cursor);
    semir::TypeId sourceType = parseType(cursor);
    cursor.consume(TokenKind::Comma);
    semir::TypeId pointerType = parseType(cursor);
    llvm::SmallVector<semir::ValueId, 0> operands;
    operands.push_back(parseValue(pointerType, cursor));
    while (cursor.consume(TokenKind::Comma)) {
      semir::TypeId indexType = parseType(cursor);
      operands.push_back(parseValue(indexType, cursor));
    }
    semir::TypeId resultType = Module.Types.addPointer(sourceType, 0);
    auto [inst, value] =
        add(semir::Opcode::GetElementPtr, resultType, operands, flags);
    Module.Insts.getExtra(inst).Extra0 = sourceType.getRawEncoding();
    (void)value;
    return;
  }

  if (opcodeName == "phi") {
    semir::TypeId type = parseType(cursor);
    llvm::SmallVector<semir::ValueId, 0> operands;
    while (cursor.consume(TokenKind::LBracket)) {
      semir::ValueId incoming = parseValue(type, cursor);
      cursor.consume(TokenKind::Comma);
      semir::ValueId blockValue = parseValue(Module.LabelType, cursor);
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
    semir::TypeId conditionType = parseType(cursor);
    semir::ValueId condition = parseValue(conditionType, cursor);
    cursor.consume(TokenKind::Comma);
    auto trueValue = parseTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto falseValue = parseTypedValue(cursor);
    add(semir::Opcode::Select, trueValue.first,
        {condition, trueValue.second, falseValue.second});
    return;
  }
  if (opcodeName == "call" || opcodeName == "invoke" ||
      opcodeName == "callbr") {
    semir::TypeId returnType = parseType(cursor);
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
          auto argument = parseTypedValue(cursor);
          argumentTypes.push_back(argument.first);
          operands.push_back(argument.second);
          if (!cursor.consume(TokenKind::Comma))
            break;
        }
        expect(cursor, TokenKind::RParen, ")");
      }
      calleeType = Module.Types.addFunction(returnType, argumentTypes, false);
      validateInlineAsm(calleeType, constraints, asmLocation);
      operands.insert(
          operands.begin(),
          makeConstantValue(calleeType, Module.Constants.addInlineAsm(
                                            calleeType, asmString, constraints,
                                            sideEffects)));
      argumentsParsed = true;
    } else if (cursor.at(TokenKind::GlobalName) ||
               cursor.at(TokenKind::LocalName)) {
      TokenIndex calleeIndex = cursor.getIndex();
      std::string calleeName = stripSigil(cursor.spelling());
      TokenIndex calleeNameIndex = cursor.getIndex();
      validateIntrinsicTarget(calleeName, getFunctionTargetCPU(info),
                              getFunctionTargetFeatures(info), calleeNameIndex);
      cursor.advance();
      llvm::SmallVector<semir::TypeId, 0> templateTypeArgs;
      llvm::SmallVector<semir::ConstantId, 0> templateValueArgs;
      bool isTemplateCall = false;
      auto templateIt = Templates.find(calleeName);
      if (cursor.at(TokenKind::Less) && templateIt != Templates.end()) {
        isTemplateCall = true;
        cursor.advance();
        for (const TemplateParam &param : templateIt->second.Params) {
          if (param.ParamKind == TemplateParam::Kind::Type) {
            templateTypeArgs.push_back(parseType(cursor));
          } else {
            semir::TypeId valueType = param.Type;
            if (!valueType.isValid())
              valueType = Module.Types.addInteger(64);
            templateValueArgs.push_back(parseConstant(valueType, cursor));
          }
          if (!cursor.consume(TokenKind::Comma))
            break;
        }
        expect(cursor, TokenKind::Greater, ">");
      } else if (cursor.at(TokenKind::Less)) {
        // Unknown template: consume the argument list for recovery.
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
          resolvedFunction =
              instantiateTemplate(templateIt->second, templateTypeArgs,
                                  templateValueArgs, calleeNameIndex);
        }
        auto fit = resolvedFunction.isValid() ? FunctionNames.end()
                                              : FunctionNames.find(calleeName);
        if (isTemplateCall && resolvedFunction.isValid()) {
          semir::Function &callee =
              Module.Functions[resolvedFunction.getRawEncoding()];
          calleeType = callee.Type;
          operands.push_back(makeConstantValue(
              callee.Type,
              Module.Constants.addFunction(callee.Type, resolvedFunction)));
        } else if (fit == FunctionNames.end()) {
          error(DiagnosticID::err_unknown_symbol, calleeIndex, {calleeName});
          calleeType = Module.Types.addFunction(returnType, {}, true);
          operands.push_back(makeConstantValue(
              calleeType, Module.Constants.addSimple(semir::ConstantKind::Undef,
                                                     calleeType)));
        } else {
          semir::Function &callee =
              Module.Functions[fit->second.getRawEncoding()];
          calleeType = callee.Type;
          operands.push_back(makeConstantValue(
              calleeType,
              Module.Constants.addFunction(callee.Type, fit->second)));
        }
      } else {
        semir::ValueId value = lookupValue(calleeName, calleeIndex, returnType);
        operands.push_back(value);
        calleeType = Module.Values.get(value).Type;
      }
    } else {
      error(DiagnosticID::err_expected_global, cursor.getIndex());
      return;
    }
    if (!argumentsParsed && cursor.consume(TokenKind::LParen)) {
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
        auto argument = parseTypedValue(cursor);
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
        std::string tag = unquote(cursor.spelling());
        cursor.advance();
        llvm::SmallVector<semir::ValueId, 0> inputs;
        if (cursor.consume(TokenKind::LParen)) {
          while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
            inputs.push_back(parseTypedValue(cursor).second);
            if (!cursor.consume(TokenKind::Comma))
              break;
          }
          expect(cursor, TokenKind::RParen, ")");
        }
        bundles.push_back({Module.Names.add(tag), std::move(inputs)});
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
      operands.push_back(parseValue(Module.LabelType, cursor));
      cursor.consumeKeyword("unwind");
      cursor.consumeKeyword("label");
      operands.push_back(parseValue(Module.LabelType, cursor));
      auto added = add(semir::Opcode::Invoke, returnType, operands);
      inst = added.first;
      value = added.second;
    } else {
      cursor.consumeKeyword("to");
      if (cursor.atKeyword("label"))
        cursor.advance();
      operands.push_back(parseValue(Module.LabelType, cursor));
      if (cursor.consume(TokenKind::LBracket)) {
        while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
          if (cursor.atKeyword("label"))
            cursor.advance();
          operands.push_back(parseValue(Module.LabelType, cursor));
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
      Module.Insts.addOperandBundle(inst, bundle.first, bundle.second);
    Module.Insts.getExtra(inst).Extra0 = calleeType.getRawEncoding();
    Module.Insts.getExtra(inst).Extra1 = argumentCount;
    // Call-site attributes.
    while (!cursor.atEnd()) {
      if (cursor.at(TokenKind::Hash) || cursor.at(TokenKind::String) ||
          (cursor.at(TokenKind::Identifier) &&
           isAttributeKeyword(cursor.spelling()))) {
        llvm::SmallVector<semir::AttributeId, 0> callAttributes;
        parseAttributes(cursor, callAttributes, false);
        for (semir::AttributeId attribute : callAttributes)
          Module.Insts.addAttribute(inst, attribute);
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
    semir::TypeId type = parseType(cursor);
    semir::ValueId lhs = parseValue(type, cursor);
    cursor.consume(TokenKind::Comma);
    semir::ValueId rhs = parseValue(type, cursor);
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
    semir::TypeId type = parseType(cursor);
    semir::ValueId operand = parseValue(type, cursor);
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
    semir::TypeId sourceType = parseType(cursor);
    semir::ValueId operand = parseValue(sourceType, cursor);
    cursor.consumeKeyword("to");
    semir::TypeId targetType = parseType(cursor);
    add(castIt->second, targetType, {operand}, flags);
    return;
  }

  if (opcodeName == "extractelement") {
    auto vector = parseTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto index = parseTypedValue(cursor);
    const semir::Type &vectorType = Module.Types.get(vector.first);
    semir::TypeId element(vectorType.Data0);
    add(semir::Opcode::ExtractElement, element, {vector.second, index.second});
    return;
  }
  if (opcodeName == "insertelement") {
    auto vector = parseTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto value = parseTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto index = parseTypedValue(cursor);
    add(semir::Opcode::InsertElement, vector.first,
        {vector.second, value.second, index.second});
    return;
  }
  if (opcodeName == "shufflevector") {
    auto first = parseTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto second = parseTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto mask = parseTypedValue(cursor);
    const semir::Type &maskType = Module.Types.get(mask.first);
    semir::TypeId element(Module.Types.get(first.first).Data0);
    semir::TypeId result =
        Module.Types.addVector(element, maskType.Data1, false);
    add(semir::Opcode::ShuffleVector, result,
        {first.second, second.second, mask.second});
    return;
  }
  if (opcodeName == "extractvalue") {
    auto aggregate = parseTypedValue(cursor);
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
      const semir::Type &type = Module.Types.get(resultType);
      if (type.Kind == semir::TypeKind::Struct) {
        llvm::ArrayRef<semir::TypeId> fields =
            Module.Types.getTypeList(type.Data0, type.Data1);
        if (index < fields.size())
          resultType = fields[index];
      } else if (type.Kind == semir::TypeKind::Array ||
                 type.Kind == semir::TypeKind::Vector) {
        resultType = semir::TypeId(type.Data0);
      }
    }
    auto [inst, value] = add(semir::Opcode::ExtractValue, resultType, operands);
    Module.Insts.setIndices(inst, indices);
    Module.Insts.getExtra(inst).Extra0 = indices.empty() ? 0 : indices[0];
    (void)value;
    return;
  }
  if (opcodeName == "insertvalue") {
    auto aggregate = parseTypedValue(cursor);
    cursor.consume(TokenKind::Comma);
    auto element = parseTypedValue(cursor);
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
    Module.Insts.setIndices(inst, indices);
    Module.Insts.getExtra(inst).Extra0 = indices.empty() ? 0 : indices[0];
    (void)value;
    return;
  }

  if (opcodeName == "freeze") {
    auto operand = parseTypedValue(cursor);
    add(semir::Opcode::Freeze, operand.first, {operand.second});
    return;
  }

  error(DiagnosticID::err_unsupported, node,
        {"instruction '" + opcodeName + "'"});
}

// The predicate names are used by lowering; keep them in one place.
unsigned getPredicate(llvm::StringRef name) {
  switch (name.size()) {
  default:
    break;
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

Sema::Sema(SourceManager &sourceManager, ParsedFile &parsed,
           DiagnosticEngine &diagnostics, SemaOptions options)
    : P(std::make_unique<Impl>(sourceManager, parsed, diagnostics,
                               std::move(options))) {}

Sema::~Sema() = default;

llvm::Expected<semir::Module> Sema::run() {
  P->run();
  if (P->Diagnostics.hasErrors())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "semantic analysis failed");
  return std::move(P->Module);
}

std::unique_ptr<MetaExports> Sema::takeMetaExports() {
  auto exports = std::make_unique<MetaExports>();
  for (auto &entry : P->MetaFunctions)
    if (entry.getValue().Tokens == &P->Parsed.Tokens)
      exports->MetaFunctions.try_emplace(entry.getKey(),
                                         std::move(entry.getValue()));
  for (auto &entry : P->ProcMacros)
    if (entry.getValue().Tokens == &P->Parsed.Tokens)
      exports->ProcMacros.try_emplace(entry.getKey(),
                                      std::move(entry.getValue()));
  return exports;
}

} // namespace pllvm
