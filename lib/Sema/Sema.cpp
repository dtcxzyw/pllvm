// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Sema/Sema.h"

#include "pllvm/CodeGen/CImport.h"
#include "pllvm/IR/Builder.h"
#include "pllvm/IR/IR.h"
#include "pllvm/Meta/Engine.h"
#include "pllvm/Meta/Interpreter.h"
#include "pllvm/Meta/JIT.h"
#include "pllvm/Meta/MetaPackage.h"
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
#include "llvm/ADT/ScopeExit.h"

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
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Signals.h"
#include "llvm/Support/TargetSelect.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>

namespace pllvm {

namespace {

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

bool isByteTypeName(llvm::StringRef name) {
  if (name.size() < 2 || name[0] != 'b')
    return false;
  return llvm::all_of(name.drop_front(),
                      [](char c) { return llvm::isDigit(c); });
}

bool isFloatTypeName(llvm::StringRef name) {
  return name == "half" || name == "bfloat" || name == "float" ||
         name == "double" || name == "x86_fp80" || name == "fp128" ||
         name == "ppc_fp128";
}

bool isKnownTemplateConstraint(llvm::StringRef name) {
  return llvm::StringSwitch<bool>(name)
      .Cases({"any", "integer", "float", "ptr", "numeric", "scalar", "vector",
              "aggregate", "sized"},
             true)
      .Default(false);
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

std::optional<unsigned> getPredicate(llvm::StringRef name, bool isFloat);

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
  semir::Module Module;
  Config ConfigData;

  codegen::CImporter &getCImporter() {
    if (!CImporterState) {
      codegen::CImportOptions importOptions;
      importOptions.TargetTriple = Options.TargetTriple;
      importOptions.SourceDirectory = Options.SourceDirectory;
      importOptions.IncludePaths.append(Options.CIncludePaths.begin(),
                                        Options.CIncludePaths.end());
      importOptions.SystemIncludePaths.append(
          Options.CSystemIncludePaths.begin(),
          Options.CSystemIncludePaths.end());
      importOptions.Defines.append(Options.CDefines.begin(),
                                   Options.CDefines.end());
      importOptions.Standard = Options.CStandard;
      importOptions.CacheDir = Options.CCacheDir;
      importOptions.Verbose = Options.Verbose;
      CImporterState = std::make_unique<codegen::CImporter>(
          Module, std::move(importOptions), *this, Diagnostics);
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
  findMetaFunction(llvm::StringRef name) const override {
    auto found = MetaFunctions.find(name);
    return found == MetaFunctions.end() ? nullptr : &found->second;
  }

  std::optional<llvm::APInt>
  findMetaConstant(llvm::StringRef name) const override {
    const ConstValue *binding = findLocalConst(name);
    if (!binding) {
      auto found = ConstValues.find(name);
      if (found != ConstValues.end())
        binding = &found->second;
    }
    if (!binding)
      return std::nullopt;
    const semir::Constant &constant = Module.Constants.get(binding->Value);
    if (constant.Kind != semir::ConstantKind::Integer)
      return std::nullopt;
    return Module.Constants.getInteger(binding->Value);
  }

  semir::TypeId parseTypeRange(TokenIndex begin, TokenIndex end,
                               TokenIndex &next) override {
    Cursor cursor(this->syntax().Tokens, begin, end);
    semir::TypeId type = parseType(cursor);
    next = cursor.getIndex();
    return type;
  }
  semir::ValueId parseValueRange(semir::TypeId type, TokenIndex begin,
                                 TokenIndex end, TokenIndex &next) override {
    Cursor cursor(this->syntax().Tokens, begin, end);
    semir::ValueId value = parseValue(type, cursor);
    next = cursor.getIndex();
    return value;
  }
  semir::ConstantId parseConstantRange(semir::TypeId type, TokenIndex begin,
                                       TokenIndex end,
                                       TokenIndex &next) override {
    Cursor cursor(this->syntax().Tokens, begin, end);
    semir::ConstantId constant = parseConstant(type, cursor);
    next = cursor.getIndex();
    return constant;
  }
  semir::ConstantId parseTemplateIntExpression(semir::TypeId type,
                                               TokenIndex begin, TokenIndex end,
                                               TokenIndex &next) override {
    Cursor cursor(this->syntax().Tokens, begin, end);
    if (cursor.at(TokenKind::MetaName) &&
        cursor.peek(1).Kind != TokenKind::Plus &&
        cursor.peek(1).Kind != TokenKind::Minus &&
        cursor.peek(1).Kind != TokenKind::Star &&
        cursor.peek(1).Kind != TokenKind::Slash &&
        cursor.peek(1).Kind != TokenKind::Percent &&
        cursor.peek(1).Kind != TokenKind::LessLess &&
        cursor.peek(1).Kind != TokenKind::GreaterGreater &&
        cursor.peek(1).Kind != TokenKind::Ampersand &&
        cursor.peek(1).Kind != TokenKind::Pipe &&
        cursor.peek(1).Kind != TokenKind::Caret) {
      std::string name = stripSigil(cursor.spelling());
      cursor.advance();
      next = cursor.getIndex();
      if (auto constant = getConstValue(name))
        return *constant;
    }
    llvm::APInt value = parseMetaIntExpr(cursor, 1024);
    next = cursor.getIndex();
    unsigned bits = 64;
    if (type.isValid() &&
        Module.Types.get(type).Kind == semir::TypeKind::Integer)
      bits = Module.Types.get(type).Data0;
    bool inRange = value.isNegative() ? value.getSignificantBits() <= bits
                                      : value.getActiveBits() <= bits;
    if (!inRange) {
      llvm::SmallString<40> text;
      value.toString(text, 10, true);
      error(DiagnosticID::err_integer_range, begin,
            {text.str().str(), std::to_string(bits)});
      value = value.trunc(bits);
    }
    return Module.Constants.addInteger(type, value.sextOrTrunc(bits));
  }
  void parseAttributeRange(
      TokenIndex begin, TokenIndex end,
      llvm::SmallVectorImpl<semir::AttributeId> &attributes) override {
    Cursor cursor(this->syntax().Tokens, begin, end);
    parseAttributes(cursor, attributes, false);
  }
  void reportError(DiagnosticID id, TokenIndex location,
                   llvm::ArrayRef<std::string> args) override {
    error(id, location, args);
  }
  semir::FunctionId findFunction(llvm::StringRef name) override {
    auto found = FunctionNames.find(name);
    if (found != FunctionNames.end())
      return found->second;
    auto dependency = TemplateDependencyFunctions.find(name);
    if (dependency != TemplateDependencyFunctions.end())
      return dependency->second;
    if (importTemplateDependencyFunction(name))
      return TemplateDependencyFunctions[name];
    return semir::FunctionId();
  }
  semir::FunctionId findOrCreateDeferredFunction(llvm::StringRef name,
                                                 semir::TypeId returnType,
                                                 TokenIndex location) override {
    auto existing = DeferredFunctions.find(name);
    if (existing != DeferredFunctions.end())
      return existing->second;
    if (CImporterState && CImporterState->isSkippedMacro(name))
      error(DiagnosticID::err_c_abi, location,
            {"function-like C macro '" + name.str() +
             "' cannot be imported; write a wrapper function"});
    semir::TypeId type = Module.Types.addFunction(returnType, {}, true);
    semir::Function function;
    function.Name = Module.Names.add(name);
    function.Type = type;
    function.IsDeclaration = true;
    function.IsExternal = true;
    function.IsPlaceholder = true;
    semir::FunctionId id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(function);
    DeferredFunctions[name] = id;
    DeferredLocations[id.getRawEncoding()] = location;
    return id;
  }
  const TemplateDef *findTemplateDefinition(llvm::StringRef name);
  bool hasTemplate(llvm::StringRef name) override {
    return findTemplateDefinition(name) != nullptr;
  }
  bool templateParamIsType(llvm::StringRef name, size_t index) override {
    const TemplateDef *definition = findTemplateDefinition(name);
    if (!definition || index >= definition->Params.size())
      return false;
    return definition->Params[index].ParamKind == TemplateParam::Kind::Type;
  }
  semir::TypeId templateParamType(llvm::StringRef name, size_t index) override {
    const TemplateDef *definition = findTemplateDefinition(name);
    if (!definition || index >= definition->Params.size())
      return semir::TypeId();
    return definition->Params[index].Type;
  }
  semir::FunctionId
  instantiateTemplate(llvm::StringRef name,
                      llvm::ArrayRef<semir::TypeId> typeArgs,
                      llvm::ArrayRef<semir::ConstantId> valueArgs,
                      TokenIndex location) override {
    const TemplateDef *definition = findTemplateDefinition(name);
    if (!definition)
      return semir::FunctionId();
    return instantiateTemplate(*definition, typeArgs, valueArgs, location);
  }
  llvm::StringRef functionTargetCPU() override {
    return ActiveFunctionInfo ? getFunctionTargetCPU(*ActiveFunctionInfo)
                              : llvm::StringRef();
  }
  llvm::StringRef functionTargetFeatures() override {
    return ActiveFunctionInfo ? getFunctionTargetFeatures(*ActiveFunctionInfo)
                              : llvm::StringRef();
  }
  semir::ValueId emitInstruction(const InstructionEmission &emission) override {
    ParseTree &tree = this->syntax().Tree;
    TokenIndex location = emission.OpcodeToken.isValid() ? emission.OpcodeToken
                                                         : emission.Location;
    uint32_t firstChild = static_cast<uint32_t>(tree.size());
    TokenIndex end = location;
    std::pair<TokenIndex, TokenIndex> typeRange = emission.TypeRange;
    if (!typeRange.first.isValid())
      typeRange = {location, location};
    if (emission.Type.isValid()) {
      (void)tree.addNode(NodeKind::Type, typeRange.first, typeRange.second,
                         static_cast<uint32_t>(tree.size()));
      if (typeRange.second.getRawEncoding() > end.getRawEncoding())
        end = typeRange.second;
    }
    for (size_t i = 0; i != emission.Operands.size(); ++i) {
      semir::ValueId operand = emission.Operands[i];
      OperandRole role = OperandRole::Value;
      if (operand.isValid()) {
        const semir::Value &value = Module.Values.get(operand);
        if (value.Kind == semir::ValueKind::BasicBlock)
          role = OperandRole::Block;
        else if (value.Kind == semir::ValueKind::Function)
          role = OperandRole::Function;
        else if (value.Kind == semir::ValueKind::Constant)
          role = OperandRole::Constant;
      }
      std::pair<TokenIndex, TokenIndex> range =
          i < emission.OperandRanges.size()
              ? emission.OperandRanges[i]
              : std::pair<TokenIndex, TokenIndex>{location, location};
      if (!range.first.isValid())
        range = {location, location};
      NodeId operandNode =
          tree.addNode(NodeKind::Operand, range.first, range.second,
                       static_cast<uint32_t>(tree.size()));
      tree.getNode(operandNode).Flags = static_cast<uint16_t>(role);
      if (range.second.getRawEncoding() > end.getRawEncoding())
        end = range.second;
    }
    auto addAttributeNode = [&](TokenIndex begin, TokenIndex attributeEnd) {
      NodeId attributeNode =
          tree.addNode(NodeKind::Attribute, begin, attributeEnd,
                       static_cast<uint32_t>(tree.size()));
      tree.getNode(attributeNode).Flags =
          static_cast<uint16_t>(OperandRole::Attribute);
      if (attributeEnd.getRawEncoding() > end.getRawEncoding())
        end = attributeEnd;
    };
    for (size_t i = 0; i != emission.Attributes.size(); ++i)
      addAttributeNode(i < emission.AttributeRanges.size()
                           ? emission.AttributeRanges[i].first
                           : location,
                       i < emission.AttributeRanges.size()
                           ? emission.AttributeRanges[i].second
                           : location);
    for (size_t i = 0; i != emission.ReturnAttributes.size(); ++i)
      addAttributeNode(i < emission.ReturnAttributeRanges.size()
                           ? emission.ReturnAttributeRanges[i].first
                           : location,
                       i < emission.ReturnAttributeRanges.size()
                           ? emission.ReturnAttributeRanges[i].second
                           : location);
    for (size_t argumentIndex = 0;
         argumentIndex != emission.ArgumentAttributes.size(); ++argumentIndex) {
      llvm::ArrayRef<semir::AttributeId> argument =
          emission.ArgumentAttributes[argumentIndex];
      for (size_t i = 0; i != argument.size(); ++i) {
        bool hasRange =
            argumentIndex < emission.ArgumentAttributeRanges.size() &&
            i < emission.ArgumentAttributeRanges[argumentIndex].size();
        addAttributeNode(
            hasRange ? emission.ArgumentAttributeRanges[argumentIndex][i].first
                     : location,
            hasRange ? emission.ArgumentAttributeRanges[argumentIndex][i].second
                     : location);
      }
    }
    for (size_t i = 0; i != emission.Metadata.size(); ++i) {
      std::pair<TokenIndex, TokenIndex> range =
          i < emission.MetadataRanges.size()
              ? emission.MetadataRanges[i]
              : std::pair<TokenIndex, TokenIndex>{location, location};
      NodeId metadataNode =
          tree.addNode(NodeKind::Metadata, range.first, range.second,
                       static_cast<uint32_t>(tree.size()));
      tree.getNode(metadataNode).Flags =
          static_cast<uint16_t>(OperandRole::Metadata);
      if (range.second.getRawEncoding() > end.getRawEncoding())
        end = range.second;
    }
    for (size_t i = 0; i != emission.Bundles.size(); ++i) {
      std::pair<TokenIndex, TokenIndex> range =
          i < emission.BundleRanges.size()
              ? emission.BundleRanges[i]
              : std::pair<TokenIndex, TokenIndex>{location, location};
      NodeId bundleNode =
          tree.addNode(NodeKind::OperandBundle, range.first, range.second,
                       static_cast<uint32_t>(tree.size()));
      tree.getNode(bundleNode).Flags =
          static_cast<uint16_t>(OperandRole::Bundle);
      if (range.second.getRawEncoding() > end.getRawEncoding())
        end = range.second;
    }
    NodeId syntaxNode =
        tree.addNode(NodeKind::InstructionSyntax, location, end, firstChild);
    tree.getNode(syntaxNode).Flags = static_cast<uint16_t>(emission.Kind);

    semir::InstId inst =
        Module.Insts.add(emission.Kind, emission.Type, emission.Operands,
                         syntaxNode, emission.Flags);
    semir::InstExtra &extra = Module.Insts.getExtra(inst);
    extra.FastMathFlags = emission.FastMathFlags;
    extra.Predicate = emission.Predicate;
    extra.CallingConv = emission.CallingConv;
    extra.TailCallKind = emission.TailCallKind;
    extra.Alignment = emission.Alignment;
    extra.CallAddressSpace = emission.CallAddressSpace;
    extra.Extra0 = emission.Extra0;
    extra.Extra1 = emission.Extra1;
    extra.Extra2 = emission.Extra2;
    if (!emission.Indices.empty())
      Module.Insts.setIndices(inst, emission.Indices);
    for (const InstructionBundle &bundle : emission.Bundles)
      Module.Insts.addOperandBundle(inst, bundle.Tag, bundle.Inputs);
    for (semir::AttributeId attribute : emission.Attributes)
      Module.Insts.addAttribute(inst, attribute);
    Module.Insts.setReturnAttributes(inst, emission.ReturnAttributes);
    for (size_t i = 0; i != emission.ArgumentAttributes.size(); ++i)
      Module.Insts.setArgumentAttributes(inst, i,
                                         emission.ArgumentAttributes[i]);
    for (const semir::MetadataAttachment &attachment : emission.Metadata)
      Module.Insts.addMetadataAttachment(inst, attachment);
    if (emission.Location.isValid()) {
      SourceLocation sourceLocation =
          this->syntax().Tokens.getLocation(emission.Location);
      LineCol lineCol = SourceManagerRef.getLineCol(sourceLocation);
      Module.InstDebugLocs.resize(Module.Insts.size());
      Module.InstDebugLocs[inst.getRawEncoding()] = {lineCol.line,
                                                     lineCol.column};
    }
    Module.Blocks.addInstruction(emission.Block, inst);
    if (emission.Type.isValid() &&
        Module.Types.get(emission.Type).Kind != semir::TypeKind::Void) {
      semir::ValueId value = Module.Values.add(
          semir::ValueKind::Instruction, emission.Type, inst.getRawEncoding());
      if (!emission.ResultName.empty()) {
        NamedValues[emission.ResultName] = value;
        resolveDeferredLocal(Module.Blocks.get(emission.Block).Parent,
                             emission.ResultName, value);
      }
      return value;
    }
    if (!emission.ResultName.empty())
      error(DiagnosticID::err_invalid_instruction, emission.Location,
            {"a void instruction cannot produce a value"});
    return semir::ValueId();
  }

  bool hasFunction(llvm::StringRef name) const override {
    return FunctionNames.count(name) != 0;
  }
  void addFunction(llvm::StringRef name, semir::FunctionId id) override {
    FunctionNames[name] = id;
  }
  bool hasGlobal(llvm::StringRef name) const override {
    return GlobalNames.count(name) != 0;
  }
  void addGlobal(llvm::StringRef name, semir::GlobalId id) override {
    GlobalNames[name] = id;
  }
  bool hasConstant(llvm::StringRef name) const override {
    return findLocalConst(name) || ConstValues.count(name) != 0;
  }
  void addConstant(llvm::StringRef name, semir::TypeId type,
                   semir::ConstantId value) override {
    storeConstant(name, ConstValue{type, value}, TokenIndex());
  }
  void addNamedType(llvm::StringRef name, semir::TypeId type) override {
    NamedTypes[name] = type;
  }
  void applyFunctionDefaults(semir::Function &function) override {
    applyDefaultAttributes(function, true);
  }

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
  llvm::StringMap<semir::AliasId> AliasIds;
  llvm::StringSet<> ImportedSymbols;
  llvm::StringSet<> UsedImportedSymbols;
  llvm::StringMap<semir::ValueId> NamedValues;
  llvm::StringMap<semir::BlockId> NamedBlocks;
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
  llvm::DenseMap<uint32_t, llvm::SmallVector<NodeId, 1>> TypeNodesAt;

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
  static uint64_t procInt(const ProcValue &value) {
    return value.Integer.getZExtValue();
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
  TokenIndex ActiveProcInvocation;
  struct PendingProcMacro {
    std::string Name;
    TokenIndex Begin;
    TokenIndex End;
    semir::BlockId Block;
    TokenIndex Location;
    size_t InsertIndex = 0;
  };
  struct PendingBlockCheck {
    semir::BlockId Block;
    NodeId Node;
  };
  llvm::SmallVector<PendingProcMacro, 0> PendingProcMacros;
  llvm::SmallVector<PendingBlockCheck, 0> PendingBlockChecks;
  bool RanProcMacro = false;
  TokenIndex LastProcMacroLocation;

  struct CompileTimeRuntime : meta::Runtime {
    Impl &Self;
    bool AllowBuilder;
    CompileTimeRuntime(Impl &self, bool allowBuilder)
        : Self(self), AllowBuilder(allowBuilder) {}
    llvm::Expected<meta::Value> findConstant(llvm::StringRef name) override {
      return Self.findMetaConstantValue(name);
    }
    llvm::Expected<meta::Value> call(llvm::StringRef callee,
                                     llvm::ArrayRef<meta::Value> arguments,
                                     TokenIndex location) override {
      return Self.callCompileTime(callee, arguments, location, AllowBuilder);
    }
    llvm::Expected<meta::Value> resolveType(llvm::StringRef spelling,
                                            TokenIndex location) override {
      return Self.resolveTypeValue(spelling, location);
    }
    llvm::Expected<meta::Value>
    evaluatePredicate(llvm::StringRef expression,
                      TokenIndex location) override {
      (void)location;
      return meta::Value::integer(
          llvm::APInt(1, Self.ConfigData.evaluate(expression) ? 1 : 0));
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

  Impl(SourceManager &sourceManager, ParsedFile &parsed,
       DiagnosticEngine &diagnostics, SemaOptions options)
      : SourceManagerRef(sourceManager), Parsed(parsed),
        Diagnostics(diagnostics), Options(std::move(options)) {
    ConfigData.setTarget(Options.TargetTriple);
    ConfigData.setTargetFeatures(Options.TargetFeatures);
    ConfigData.setTargetCPU(Options.TargetCPU);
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
    return this->syntax().Tokens.getLocation(index);
  }
  SourceRange range(NodeId node) const {
    return this->syntax().Tree.getSourceRange(this->syntax().Tokens, node);
  }
  llvm::StringRef spelling(TokenIndex index) const {
    return this->syntax().Tokens.getSpelling(index);
  }

  void error(DiagnosticID id, TokenIndex index,
             llvm::ArrayRef<std::string> args = {}) {
    Diagnostics.report(id, location(index), args);
  }
  void error(DiagnosticID id, NodeId node,
             llvm::ArrayRef<std::string> args = {}) {
    Diagnostics.report(
        id, this->syntax().Tree.getLocation(this->syntax().Tokens, node), args);
  }

  bool expect(Cursor &cursor, TokenKind kind, llvm::StringRef what) {
    if (cursor.consume(kind))
      return true;
    Diagnostics.report(DiagnosticID::err_expected_token,
                       this->syntax().Tokens.getLocation(cursor.getIndex()),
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
  llvm::Error validateCGlobalType(semir::TypeId type, NodeId node);
  void prepareGlobals();
  void prepareBuiltinGlobals();
  void prepareFunctions();
  void preinstantiateTemplates();
  void resolveDeferredFunctions();
  void prepareTemplates();
  void parseTemplateDefinition(NodeId node);
  void prepareProcMacros();
  void prepareMetaFunctions();
  void importMetaDefinitions();
  void parseMetaFunction(NodeId node);
  std::optional<llvm::APInt>
  evaluateMetaFunction(llvm::StringRef name, llvm::ArrayRef<llvm::APInt> args,
                       TokenIndex location);
  llvm::Expected<meta::Value>
  evaluateMetaFunctionValue(llvm::StringRef name,
                            llvm::ArrayRef<meta::Value> args,
                            TokenIndex location);
  std::optional<llvm::APInt>
  evaluateMetaFunctionJIT(const MetaFunctionDef &definition,
                          llvm::ArrayRef<llvm::APInt> arguments,
                          meta::ValueKind returnKind, unsigned returnBits);
  void parseProcMacroDefinition(NodeId node);
  void executeProcMacro(llvm::StringRef name, Cursor &invocation,
                        semir::BlockId currentBlock, TokenIndex location);
  ProcValue evalProcArg(Cursor &cursor);
  ProcValue evalProcCall(llvm::StringRef name, Cursor &cursor);
  ProcValue evalProcCallValues(llvm::StringRef name,
                               llvm::ArrayRef<ProcValue> args,
                               TokenIndex location);
  ProcValue emitProcInstruction(semir::BlockId block, semir::Opcode kind,
                                semir::TypeId type,
                                llvm::ArrayRef<semir::ValueId> operands,
                                TokenIndex location, uint16_t flags = 0,
                                uint32_t alignment = 0, uint16_t predicate = 0,
                                uint32_t extra0 = 0, uint32_t extra1 = 0,
                                uint32_t extra2 = 0, uint8_t tail = 0,
                                uint16_t callingConv = 0, uint16_t fastMath = 0,
                                llvm::StringRef name = {});
  ProcValue toHandle(semir::TypeId type);
  meta::Value toMetaValue(const ProcValue &value) const;
  ProcValue fromMetaValue(const meta::Value &value) const;
  meta::Value procSpanValue(meta::ValueKind kind, uint64_t handle,
                            TokenIndex begin, TokenIndex end);
  llvm::Expected<meta::Value> findMetaConstantValue(llvm::StringRef name);
  llvm::Expected<meta::Value> resolveTypeValue(llvm::StringRef spelling,
                                               TokenIndex location);
  llvm::Expected<meta::Value> callCompileTime(llvm::StringRef callee,
                                              llvm::ArrayRef<meta::Value> args,
                                              TokenIndex location,
                                              bool allowBuilder);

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
  void refreshTypeIndex();
  semir::TypeId lookupNamedType(llvm::StringRef name,
                                TokenIndex location) override;
  semir::TypeId lookupTypeBinding(llvm::StringRef name) override;
  bool lookupMetaInteger(llvm::StringRef name, uint64_t &value) override;
  void reportTypeError(DiagnosticID id, TokenIndex location,
                       llvm::ArrayRef<std::string> args) override;
  semir::ConstantId parseConstant(semir::TypeId type, Cursor &cursor,
                                  unsigned depth = 0);
  semir::ConstantId parseTemplateReference(semir::TypeId expected,
                                           Cursor &cursor, unsigned depth);
  semir::ConstantId lowerConstant(NodeId node, semir::TypeId type,
                                  unsigned depth);
  semir::TypeId parseNodeType(NodeId node);
  std::pair<semir::TypeId, semir::ConstantId>
  parseTypedConstant(Cursor &cursor, unsigned depth = 0);
  semir::ValueId parseValue(semir::TypeId type, Cursor &cursor,
                            unsigned depth = 0);
  semir::MetadataId parseMetadataOperand(Cursor &cursor, unsigned depth = 0);
  bool parseMetadataAttachment(
      Cursor &cursor,
      llvm::SmallVectorImpl<semir::MetadataAttachment> &attachments);
  std::pair<semir::TypeId, semir::ValueId> parseTypedValue(Cursor &cursor,
                                                           unsigned depth = 0);
  semir::ValueId makeConstantValue(semir::TypeId type,
                                   semir::ConstantId constant);
  semir::ValueId makeBlockValue(semir::BlockId block);
  semir::ValueId lookupValue(llvm::StringRef name, TokenIndex index,
                             semir::TypeId expected) override;
  void resolveDeferredLocal(semir::FunctionId function, llvm::StringRef name,
                            semir::ValueId definition);
  void reportUnresolvedDeferredLocals();
  std::string typeSpelling(semir::TypeId type) const;
  semir::ValueId lookupGlobal(llvm::StringRef name, TokenIndex index,
                              semir::TypeId expected);
  semir::FunctionId getOrCreateFunction(llvm::StringRef name);
  semir::GlobalId getOrCreateGlobal(llvm::StringRef name);
  void parseAttributes(Cursor &cursor,
                       llvm::SmallVectorImpl<semir::AttributeId> &attrs,
                       bool stopAtBrace);
  semir::AttributeId parseSingleAttribute(Cursor &cursor);
  void parseLinkageAndVisibility(Cursor &cursor, semir::Linkage &linkage,
                                 semir::Visibility &visibility,
                                 semir::DLLStorageClass &dllStorage,
                                 bool &dsoLocal);
  bool parseFastMath(Cursor &cursor, uint16_t &flags);
  bool parseFastMathFlags(Cursor &cursor, uint16_t &flags);
  void prepareFastMathDefault();
  llvm::StringRef parseGlobalName(Cursor &cursor);
  llvm::StringRef parseLocalName(Cursor &cursor);
  std::string parseString(Cursor &cursor);
  std::string sourceText(const TokenizedBuffer &tokens, TokenIndex begin,
                         TokenIndex end);
  std::string templateSourceText(const TemplateDef &definition);
  bool isCompileTimeOnlyType(semir::TypeId type) const;
  llvm::Expected<meta::Value> evaluateInlineMetaBlock(TokenIndex open,
                                                      TokenIndex close,
                                                      semir::TypeId resultType);
  semir::ConstantId materializeMetaConstant(semir::TypeId type,
                                            const meta::Value &value,
                                            TokenIndex location);
  void validateRuntimeType(semir::TypeId type, TokenIndex location);
  semir::ConstantId parseIntegerConstant(semir::TypeId type,
                                         llvm::StringRef spelling);
  semir::ConstantId parseFloatConstant(semir::TypeId type,
                                       llvm::StringRef spelling);
  semir::Opcode parseOpcode(llvm::StringRef spelling) const;
  void prepareConstants();
  void prepareMetadata();
  void importDeclarations();
  void importCHeaders();
  void createCExportWrappers();
  semir::TypeId importType(const semir::Module &source, semir::TypeId type,
                           llvm::DenseMap<uint32_t, semir::TypeId> &cache);
  semir::ConstantId
  importConstant(const semir::Module &source, semir::ConstantId constant,
                 llvm::DenseMap<uint32_t, semir::ConstantId> &cache,
                 llvm::DenseMap<uint32_t, semir::TypeId> &typeCache);
  const ConstValue *findLocalConst(llvm::StringRef name) const;
  void storeConstant(llvm::StringRef name, ConstValue value,
                     TokenIndex location);
  void evaluateFunctionConstants(const FunctionInfo &info);
  void parseConst(NodeId node);
  void parseStaticAssert(NodeId node);
  void reportStaticAssertFailure(NodeId node, llvm::StringRef message);
  bool parseMetaArgument(Cursor &cursor, meta::Value &value);
  bool parseMetaArguments(Cursor &cursor,
                          llvm::SmallVectorImpl<meta::Value> &arguments);
  unsigned getPointerWidth() const;
  uint64_t getTypeSize(semir::TypeId type) const;
  uint64_t getTypeAlign(semir::TypeId type) const;
  bool evaluateMetaPredicate(llvm::StringRef function, Cursor &cursor,
                             bool &condition);
  llvm::APInt parseMetaIntExpr(Cursor &cursor, unsigned width,
                               unsigned minPrecedence = 0);
  std::optional<semir::ConstantId> getConstValue(llvm::StringRef name);
  bool sameType(semir::TypeId lhs, semir::TypeId rhs) const;
  bool importTemplateDependencyType(llvm::StringRef name);
  bool importTemplateDependencyConstant(llvm::StringRef name);
  bool importTemplateDependencyFunction(llvm::StringRef name);
  bool importTemplateDependencyTemplate(llvm::StringRef name);
  std::string dependencyTemplateKey(llvm::StringRef name);
  bool evaluateAssertion(Cursor &cursor);
  bool isTerminatorNode(NodeId node) const {
    return this->syntax().Tree.getNodeKind(node) == NodeKind::Terminator;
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
  void
  validateTargetAttributeTargets(llvm::ArrayRef<semir::AttributeId> attributes,
                                 TokenIndex location);
  bool validateInlineAsm(semir::TypeId functionType,
                         llvm::StringRef constraints,
                         TokenIndex location) override;
  bool validateInlineAsmTarget(llvm::StringRef constraints,
                               TokenIndex location);
  void validateIntrinsicSignature(semir::TypeId functionType,
                                  llvm::StringRef name, TokenIndex location);
  void validateIntrinsicTarget(llvm::StringRef name, llvm::StringRef targetCPU,
                               llvm::StringRef targetFeatures,
                               TokenIndex location) override;
  std::string getEffectiveTriple() const;
  llvm::StringRef getFunctionTargetFeatures(const FunctionInfo &info) const;
  llvm::StringRef getFunctionTargetCPU(const FunctionInfo &info) const;
  bool evaluateAttributeRange(TokenIndex begin, TokenIndex end) const;
  bool isTypeKeyword(llvm::StringRef spelling) const;
  size_t getFixedParamCount(semir::TypeId functionType) const;
  void applyDefaultAttributes(semir::Function &function, bool cImport = false);
};

bool Sema::Impl::evaluateAttributeRange(TokenIndex begin,
                                        TokenIndex end) const {
  for (uint32_t i = begin.getRawEncoding(); i <= end.getRawEncoding(); ++i) {
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(i))
             .is(TokenKind::Identifier) ||
        this->syntax().Tokens.getSpelling(TokenIndex(i)) != "cfg")
      continue;
    uint32_t open = i + 1;
    if (open > end.getRawEncoding() ||
        !this->syntax().Tokens.getToken(TokenIndex(open)).is(TokenKind::LParen))
      continue;
    unsigned depth = 1;
    std::string predicate;
    for (uint32_t j = open + 1; j <= end.getRawEncoding(); ++j) {
      const Token &token = this->syntax().Tokens.getToken(TokenIndex(j));
      if (token.is(TokenKind::LParen))
        ++depth;
      else if (token.is(TokenKind::RParen)) {
        if (--depth == 0)
          break;
      } else if (!predicate.empty()) {
        predicate += ' ';
      }
      if (!token.is(TokenKind::LParen) && !token.is(TokenKind::RParen))
        predicate += this->syntax().Tokens.getSpelling(TokenIndex(j)).str();
    }
    if (!ConfigData.evaluate(predicate))
      return false;
  }
  return true;
}

bool Sema::Impl::hasAttribute(NodeId item, llvm::StringRef name) const {
  uint32_t position = this->syntax().Tree.getTokenIndex(item).getRawEncoding();
  while (position >= 2) {
    uint32_t close = position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(close))
             .is(TokenKind::RBracket))
      break;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(open))
              .is(TokenKind::RBracket))
        ++depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(open))
                   .is(TokenKind::LBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 || !this->syntax()
                          .Tokens.getToken(TokenIndex(open - 1))
                          .is(TokenKind::Hash))
      break;
    for (uint32_t i = open + 1; i < close; ++i)
      if (this->syntax().Tokens.getSpelling(TokenIndex(i)) == name)
        return true;
    position = open - 1;
  }
  return false;
}

void Sema::Impl::parseTargetAttribute(NodeId item, semir::Function &function) {
  uint32_t position = this->syntax().Tree.getTokenIndex(item).getRawEncoding();
  while (position >= 2) {
    uint32_t close = position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(close))
             .is(TokenKind::RBracket))
      break;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(open))
              .is(TokenKind::RBracket))
        ++depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(open))
                   .is(TokenKind::LBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 || !this->syntax()
                          .Tokens.getToken(TokenIndex(open - 1))
                          .is(TokenKind::Hash))
      break;
    uint32_t target = 0;
    for (uint32_t i = open + 1; i < close; ++i)
      if (this->syntax().Tokens.getSpelling(TokenIndex(i)) == "target") {
        target = i;
        break;
      }
    if (target != 0) {
      Cursor cursor(this->syntax().Tokens, TokenIndex(target + 1),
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

void Sema::Impl::validateTargetAttributeTargets(
    llvm::ArrayRef<semir::AttributeId> attributes, TokenIndex location) {
  llvm::Triple triple(getEffectiveTriple());
  for (semir::AttributeId id : attributes) {
    const semir::Attribute &attribute = Module.Attributes.get(id);
    if (attribute.Kind != semir::AttributeKind::String &&
        attribute.Kind != semir::AttributeKind::Enum)
      continue;
    llvm::StringRef name = Module.Names.get(attribute.Name);
    size_t dash = name.find('-');
    if (dash == llvm::StringRef::npos)
      continue;
    llvm::StringRef prefix = name.take_front(dash);
    llvm::StringRef arch;
    if (prefix == "x86")
      arch = "x86";
    else if (prefix == "aarch64")
      arch = "aarch64";
    else if (prefix == "arm")
      arch = "arm";
    else if (prefix == "riscv")
      arch = "riscv";
    else if (prefix == "amdgpu")
      arch = "amdgcn";
    else if (prefix == "nvptx")
      arch = "nvptx";
    else if (prefix == "wasm")
      arch = "wasm";
    else if (prefix == "sparc")
      arch = "sparc";
    else if (prefix == "mips")
      arch = "mips";
    else if (prefix == "ppc" || prefix == "powerpc")
      arch = "ppc";
    else if (prefix == "s390x")
      arch = "systemz";
    else if (prefix == "hexagon")
      arch = "hexagon";
    else if (prefix == "bpf")
      arch = "bpf";
    else if (prefix == "loongarch")
      arch = "loongarch";
    if (arch.empty())
      continue;
    if (!triple.getArchName().starts_with(arch))
      error(
          DiagnosticID::err_unsupported_construct, location,
          {"attribute '" + name.str() + "' for target " + triple.getTriple()});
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
  uint32_t position = this->syntax().Tree.getTokenIndex(item).getRawEncoding();
  while (position >= 2) {
    uint32_t close = position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(close))
             .is(TokenKind::RBracket))
      break;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(open))
              .is(TokenKind::RBracket))
        ++depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(open))
                   .is(TokenKind::LBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 || !this->syntax()
                          .Tokens.getToken(TokenIndex(open - 1))
                          .is(TokenKind::Hash))
      break;
    for (uint32_t i = open + 1; i < close; ++i) {
      if (this->syntax().Tokens.getSpelling(TokenIndex(i)) != name)
        continue;
      uint32_t value = i + 1;
      if (value < close && this->syntax()
                               .Tokens.getToken(TokenIndex(value))
                               .is(TokenKind::LParen)) {
        ++value;
        if (value < close && this->syntax()
                                 .Tokens.getToken(TokenIndex(value))
                                 .is(TokenKind::String))
          return unquote(this->syntax().Tokens.getSpelling(TokenIndex(value)));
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
  uint32_t position = this->syntax().Tree.getTokenIndex(item).getRawEncoding();
  while (position >= 2) {
    uint32_t close = position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(close))
             .is(TokenKind::RBracket))
      break;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(open))
              .is(TokenKind::RBracket))
        ++depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(open))
                   .is(TokenKind::LBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 || !this->syntax()
                          .Tokens.getToken(TokenIndex(open - 1))
                          .is(TokenKind::Hash))
      break;
    for (uint32_t i = open + 1; i < close; ++i) {
      if (this->syntax().Tokens.getSpelling(TokenIndex(i)) != name)
        continue;
      uint32_t value = i + 1;
      if (value < close && this->syntax()
                               .Tokens.getToken(TokenIndex(value))
                               .is(TokenKind::LParen)) {
        ++value;
        if (value < close && this->syntax()
                                 .Tokens.getToken(TokenIndex(value))
                                 .is(TokenKind::String)) {
          values.push_back(
              unquote(this->syntax().Tokens.getSpelling(TokenIndex(value))));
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
  uint32_t position = this->syntax().Tree.getTokenIndex(item).getRawEncoding();
  uint32_t end = this->syntax().Tree.getEndTokenIndex(item).getRawEncoding();
  while (position <= end &&
         this->syntax()
             .Tokens.getToken(TokenIndex(position))
             .is(TokenKind::Hash) &&
         position + 1 <= end &&
         this->syntax()
             .Tokens.getToken(TokenIndex(position + 1))
             .is(TokenKind::LBracket)) {
    unsigned depth = 0;
    uint32_t close = position + 1;
    for (; close <= end; ++close) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(close))
              .is(TokenKind::LBracket))
        ++depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(close))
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
  uint32_t position = this->syntax().Tree.getTokenIndex(item).getRawEncoding();
  llvm::SmallVector<std::pair<uint32_t, uint32_t>, 2> ranges;
  while (position >= 2) {
    uint32_t close = position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(close))
             .is(TokenKind::RBracket))
      break;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(open))
              .is(TokenKind::RBracket))
        ++depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(open))
                   .is(TokenKind::LBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 || open < 1)
      break;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(open - 1))
             .is(TokenKind::Hash))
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
  prepareFastMathDefault();
  prepareTemplates();
  prepareProcMacros();
  prepareMetaFunctions();
  importMetaDefinitions();
  prepareConstants();
  prepareMetadata();
  prepareFunctions();
  prepareGlobals();
  prepareBuiltinGlobals();
  for (const auto &entry : Templates) {
    const TemplateDef &definition = entry.getValue();
    llvm::StringRef name = entry.getKey();
    if (!FunctionNames.count(name) && !GlobalNames.count(name) &&
        !AliasIds.count(name))
      continue;
    const ParsedFile &file = definition.File ? *definition.File : Parsed;
    SourceLocation location =
        file.Tokens.getLocation(file.Tree.getTokenIndex(definition.Node));
    llvm::SmallVector<std::string, 1> args{name.str()};
    Diagnostics.report(DiagnosticID::err_template_name_collision, location,
                       args);
  }
  for (const ImportedModule &import : Options.ImportedModules)
    if (!import.Path.empty())
      Module.ImportPaths.push_back(import.Path);

  for (NodeId node : TypeDefinitionNodes)
    parseTypeBody(node);
  preinstantiateTemplates();
  for (NodeId item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(item) == NodeKind::MetaStaticAssert &&
        isEnabled(item))
      parseStaticAssert(item);
  }
  validateCApi();
  for (FunctionInfo &info : FunctionInfos) {
    if (info.HasBody)
      parseFunctionBody(info);
  }
  if (Options.DefaultNounwind) {
    for (const FunctionInfo &info : FunctionInfos) {
      if (!info.HasBody || !info.ID.isValid())
        continue;
      const semir::Function &function =
          Module.Functions[info.ID.getRawEncoding()];
      if (function.MayUnwind)
        continue;
      bool mayUnwind = false;
      for (semir::BlockId blockId : function.Blocks) {
        const semir::Block &block = Module.Blocks.get(blockId);
        for (semir::InstId instId : block.Insts) {
          const semir::Inst &inst = Module.Insts.get(instId);
          if (inst.Kind == semir::Opcode::Invoke) {
            mayUnwind = true;
            break;
          }
          for (semir::AttributeId attribute :
               Module.Insts.getAttributes(instId))
            if (Module.Names.get(Module.Attributes.get(attribute).Name) ==
                "may_unwind") {
              mayUnwind = true;
              break;
            }
          if (mayUnwind)
            break;
          if (inst.Kind != semir::Opcode::Call)
            continue;
          llvm::ArrayRef<semir::ValueId> operands =
              Module.Insts.getOperands(instId);
          if (operands.empty())
            continue;
          const semir::Value &callee = Module.Values.get(operands[0]);
          if (callee.Kind != semir::ValueKind::Constant)
            continue;
          const semir::Constant &constant =
              Module.Constants.get(semir::ConstantId(callee.Data));
          if (constant.Kind == semir::ConstantKind::Function &&
              Module.Functions[constant.Data0].MayUnwind)
            mayUnwind = true;
        }
        if (mayUnwind)
          break;
      }
      if (mayUnwind)
        Diagnostics.report(
            DiagnosticID::warn_may_unwind,
            this->syntax().Tree.getLocation(this->syntax().Tokens, info.Node),
            {Module.Names.get(function.Name).str()});
    }
  }

  for (NodeId item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(item) == NodeKind::MetaTemplate &&
        isEnabled(item) && hasAttribute(item, "c_export")) {
      error(DiagnosticID::err_c_abi, item,
            {"templates cannot be exported directly; provide a concrete "
             "wrapper function"});
    }
  }

  {
    llvm::StringMap<semir::ValueId> savedValues;
    savedValues.swap(NamedValues);
    llvm::StringMap<semir::BlockId> savedBlocks;
    savedBlocks.swap(NamedBlocks);
    for (NodeId item : Parsed.Items) {
      if (this->syntax().Tree.getNodeKind(item) != NodeKind::MetaItem)
        continue;
      if (!isEnabled(item))
        continue;
      Cursor cursor(this->syntax().Tokens,
                    this->syntax().Tree.getTokenIndex(item),
                    this->syntax().Tree.getEndTokenIndex(item));
      if (cursor.at(TokenKind::GlobalName) &&
          cursor.peek(1).Kind == TokenKind::Exclaim) {
        std::string name = stripSigil(cursor.spelling());
        cursor.advance(2);
        executeProcMacro(name, cursor, semir::BlockId(), cursor.getIndex());
      }
    }
    NamedValues.swap(savedValues);
    NamedBlocks.swap(savedBlocks);
  }

  llvm::DenseMap<uint32_t, size_t> generatedBefore;
  for (const PendingProcMacro &pending : PendingProcMacros) {
    semir::Block &block = Module.Blocks.get(pending.Block);
    size_t before = block.Insts.size();
    Cursor invocation(this->syntax().Tokens, pending.Begin, pending.End);
    invocation.advance(2);
    executeProcMacro(pending.Name, invocation, pending.Block, pending.Location);
    size_t after = block.Insts.size();
    size_t &generated = generatedBefore[pending.Block.getRawEncoding()];
    size_t effective = pending.InsertIndex + generated;
    if (after > before && effective <= before)
      std::rotate(block.Insts.begin() + effective, block.Insts.begin() + before,
                  block.Insts.begin() + after);
    generated += after - before;
  }
  for (const PendingBlockCheck &check : PendingBlockChecks) {
    const semir::Block &block = Module.Blocks.get(check.Block);
    bool hasTerminator = false;
    for (size_t i = 0; i != block.Insts.size(); ++i) {
      if (!semir::isTerminator(Module.Insts.get(block.Insts[i]).Kind))
        continue;
      hasTerminator = true;
      if (i + 1 != block.Insts.size())
        error(DiagnosticID::err_terminator_not_last, check.Node);
      break;
    }
    if (!hasTerminator)
      error(DiagnosticID::err_expected_terminator, check.Node,
            {Module.Names.get(block.Name).str()});
  }
  reportUnresolvedDeferredLocals();
  createCExportWrappers();
  resolveDeferredFunctions();
  if (RanProcMacro && !Diagnostics.hasErrors())
    (void)evalProcCallValues("@pllvm.verify_module", {}, LastProcMacroLocation);

  // Named module asm items are kept as source-order strings for lowering.
  for (NodeId item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(item) != NodeKind::ModuleAsm)
      continue;
    NodeKind kind = this->syntax().Tree.getNodeKind(item);
    (void)kind;
    TokenIndex start = this->syntax().Tree.getTokenIndex(item);
    TokenIndex end = this->syntax().Tree.getEndTokenIndex(item);
    for (TokenIndex i = start; i.getRawEncoding() <= end.getRawEncoding();
         i = TokenIndex(i.getRawEncoding() + 1)) {
      if (this->syntax().Tokens.getToken(i).Kind == TokenKind::String) {
        Module.ModuleAsm.push_back(
            Module.Names.add(unquote(this->syntax().Tokens.getSpelling(i))));
        break;
      }
    }
  }

  if (!Diagnostics.hasErrors()) {
    for (const ImportedModule &import : Options.ImportedModules) {
      if (llvm::StringRef(import.Path).starts_with("pllvm."))
        continue;
      auto isUsed = [&](llvm::StringRef key) {
        if (UsedImportedSymbols.contains(key))
          return true;
        LineCol importLine = SourceManagerRef.getLineCol(import.Location);
        for (uint32_t i = 0; i != Parsed.Tokens.size(); ++i) {
          TokenIndex index(i);
          if (Parsed.Tokens.getLine(index) == importLine.line)
            continue;
          llvm::StringRef spelling = Parsed.Tokens.getSpelling(index);
          if (!spelling.empty() &&
              (spelling.front() == '@' || spelling.front() == '%' ||
               spelling.front() == '$'))
            spelling = spelling.drop_front();
          if (spelling == key)
            return true;
          if (spelling.size() > key.size() && spelling.ends_with(key) &&
              spelling[spelling.size() - key.size() - 1] == '.')
            return true;
        }
        return false;
      };
      bool anyUsed = false;
      if (import.Selected.empty()) {
        for (const std::string &name : import.ExposedNames)
          if (isUsed(name)) {
            anyUsed = true;
            break;
          }
        if (!anyUsed && import.ExposedNames.empty())
          anyUsed = true;
      } else {
        for (const auto &selected : import.Selected)
          anyUsed |= isUsed(selected.second.empty() ? selected.first
                                                    : selected.second);
      }
      if (!anyUsed) {
        DiagnosticBuilder builder = Diagnostics.report(
            DiagnosticID::warn_import_unused, import.Location, {import.Path});
        if (import.Range.isValid())
          builder.addFixIt(import.Range, "");
        continue;
      }
      for (size_t i = 0; i != import.Selected.size(); ++i) {
        llvm::StringRef key = import.Selected[i].second.empty()
                                  ? import.Selected[i].first
                                  : import.Selected[i].second;
        if (isUsed(key))
          continue;
        SourceLocation location = i < import.SelectedRanges.size()
                                      ? import.SelectedRanges[i].getBegin()
                                      : import.Location;
        DiagnosticBuilder builder = Diagnostics.report(
            DiagnosticID::warn_import_unused, location, {key.str()});
        if (i < import.SelectedRanges.size())
          builder.addFixIt(import.SelectedRanges[i], "");
      }
    }
  }
  llvm::SmallVector<llvm::StringRef, 0> metaNames;
  for (const auto &entry : Templates)
    metaNames.push_back(entry.getKey());
  llvm::sort(metaNames);
  for (llvm::StringRef name : metaNames) {
    const TemplateDef &definition = Templates.find(name)->second;
    if (definition.Imported)
      continue;
    semir::MetaItem item;
    item.Name = Module.Names.add(name);
    item.Kind = semir::MetaItemKind::Template;
    item.FastMathFlags = definition.FastMathFlags;
    item.HasFastMathDefaults = definition.HasFastMathDefaults;
    item.Text = templateSourceText(definition);
    Module.MetaItems.push_back(std::move(item));
  }
  metaNames.clear();
  for (const auto &entry : MetaFunctions)
    if (entry.getValue().Tokens == &this->syntax().Tokens)
      metaNames.push_back(entry.getKey());
  llvm::sort(metaNames);
  for (llvm::StringRef name : metaNames) {
    const MetaFunctionDef &definition = MetaFunctions.find(name)->second;
    semir::MetaItem item;
    item.Name = Module.Names.add(name);
    item.Kind = semir::MetaItemKind::MetaFunction;
    item.Text =
        sourceText(*definition.Tokens, definition.Begin, definition.End);
    Module.MetaItems.push_back(std::move(item));
  }
  metaNames.clear();
  for (const auto &entry : ProcMacros)
    if (entry.getValue().Tokens == &this->syntax().Tokens)
      metaNames.push_back(entry.getKey());
  llvm::sort(metaNames);
  for (llvm::StringRef name : metaNames) {
    const ProcMacroDef &definition = ProcMacros.find(name)->second;
    semir::MetaItem item;
    item.Name = Module.Names.add(name);
    item.Kind = semir::MetaItemKind::ProcMacro;
    item.Text =
        sourceText(*definition.Tokens, definition.Begin, definition.End);
    Module.MetaItems.push_back(std::move(item));
  }
}

void Sema::Impl::prepareTypes() {
  // Register named types first so recursive definitions can refer to

  for (NodeId item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(item) != NodeKind::TypeDefinition)
      continue;
    if (!isEnabled(item))
      continue;
    TypeDefinitionNodes.push_back(item);
    TokenIndex nameIndex = this->syntax().Tree.getTokenIndex(item);
    std::string name = stripSigil(spelling(nameIndex));
    if (NamedTypes.count(name)) {
      error(DiagnosticID::err_duplicate_definition, nameIndex, {name});
      continue;
    }
    semir::NameId nameId = Module.Names.add(name);
    semir::TypeId typeId = Module.Types.addNamedStruct(nameId);
    if (!Options.ModulePath.empty())
      Module.Types.setStructModule(typeId,
                                   Module.Names.add(Options.ModulePath));
    NamedTypes[name] = typeId;
    Module.ExportedTypes.push_back({nameId, typeId});
  }
}

void Sema::Impl::prepareAttributeGroups() {
  for (NodeId item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(item) != NodeKind::AttributeGroup)
      continue;
    if (!isEnabled(item))
      continue;
    Cursor cursor(this->syntax().Tokens,
                  this->syntax().Tree.getTokenIndex(item),
                  this->syntax().Tree.getEndTokenIndex(item));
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
    llvm::StringRef spelling =
        this->syntax().Tokens.getSpelling(TokenIndex(cursor));
    if (spelling == "ptr") {
      ++cursor;
      if (cursor < limit && this->syntax()
                                .Tokens.getToken(TokenIndex(cursor))
                                .is(TokenKind::Less)) {
        ++cursor;
        CFieldInfo inner;
        if (!parseCType(cursor, limit, inner) || cursor >= limit ||
            !this->syntax()
                 .Tokens.getToken(TokenIndex(cursor))
                 .is(TokenKind::Greater))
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
      if (cursor >= limit || !this->syntax()
                                  .Tokens.getToken(TokenIndex(cursor))
                                  .is(TokenKind::Integer))
        return false;
      llvm::StringRef count =
          this->syntax().Tokens.getSpelling(TokenIndex(cursor++));
      if (cursor >= limit ||
          this->syntax().Tokens.getSpelling(TokenIndex(cursor)) != "x")
        return false;
      ++cursor;
      CFieldInfo inner;
      if (!parseCType(cursor, limit, inner) || cursor >= limit ||
          !this->syntax()
               .Tokens.getToken(TokenIndex(cursor))
               .is(TokenKind::RBracket))
        return false;
      ++cursor;
      result.Base = inner.Base;
      result.Prefix = inner.Prefix;
      result.Suffix = ("[" + count + "]" + llvm::StringRef(inner.Suffix)).str();
      return true;
    }
    if (spelling == "struct" || spelling == "union" || spelling == "enum") {
      if (cursor + 1 >= limit || !this->syntax()
                                      .Tokens.getToken(TokenIndex(cursor + 1))
                                      .is(TokenKind::Identifier))
        return false;
      result.Base = (spelling + " " +
                     this->syntax().Tokens.getSpelling(TokenIndex(cursor + 1)))
                        .str();
      cursor += 2;
      return true;
    }
    if (primitive(spelling, result.Base)) {
      ++cursor;
      return true;
    }
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(cursor))
             .is(TokenKind::Identifier))
      return false;
    result.Base = spelling.starts_with("%") ? spelling.drop_front().str()
                                            : spelling.str();
    ++cursor;
    return true;
  };

  auto parseTypeName = [&](uint32_t cursor, uint32_t limit,
                           llvm::StringRef attribute, NodeId item,
                           std::string &name) -> bool {
    if (cursor >= limit || !this->syntax()
                                .Tokens.getToken(TokenIndex(cursor))
                                .is(TokenKind::LParen))
      return false;
    ++cursor;
    if (cursor >= limit || !this->syntax()
                                .Tokens.getToken(TokenIndex(cursor))
                                .is(TokenKind::String)) {
      error(DiagnosticID::err_invalid_attribute, item,
            {("#" + attribute + " requires a string C name").str()});
      return false;
    }
    name = unquote(this->syntax().Tokens.getSpelling(TokenIndex(cursor)));
    return true;
  };

  for (NodeId item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(item) != NodeKind::TypeDefinition)
      continue;
    if (!isEnabled(item))
      continue;
    uint32_t position =
        this->syntax().Tree.getTokenIndex(item).getRawEncoding();
    if (position == 0)
      continue;
    uint32_t close = position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(close))
             .is(TokenKind::RBracket))
      continue;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(open))
              .is(TokenKind::RBracket))
        ++depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(open))
                   .is(TokenKind::LBracket)) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 || close <= open)
      continue;
    uint32_t limit = close;
    std::string targetName =
        stripSigil(this->syntax().Tokens.getSpelling(TokenIndex(position)));

    for (const char *attributeName :
         {"c_struct", "c_union", "c_enum", "c_typedef"}) {
      if (!hasAttribute(item, attributeName))
        continue;
      uint32_t cursor = open + 1;
      while (cursor < limit && this->syntax().Tokens.getSpelling(
                                   TokenIndex(cursor)) != attributeName)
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
      std::string cTypeName =
          llvm::StringRef(attributeName) == "c_enum" ? "enum " + name : name;
      Module.CTypeNames[targetName] = cTypeName;
      if (auto target = NamedTypes.find(targetName); target != NamedTypes.end())
        Module.CTypeNamesByType[target->second.getRawEncoding()] = cTypeName;
      if (llvm::StringRef(attributeName) != "c_enum")
        CIdentifierNames[name] = cNameKind(attributeName);

      if (llvm::StringRef(attributeName) == "c_typedef") {
        if (cursor < limit && this->syntax()
                                  .Tokens.getToken(TokenIndex(cursor))
                                  .is(TokenKind::Comma))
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

      while (cursor < limit && !this->syntax()
                                    .Tokens.getToken(TokenIndex(cursor))
                                    .is(TokenKind::LBrace))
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
        while (cursor < limit && !this->syntax()
                                      .Tokens.getToken(TokenIndex(cursor))
                                      .is(TokenKind::RBrace)) {
          if (!this->syntax()
                   .Tokens.getToken(TokenIndex(cursor))
                   .is(TokenKind::Identifier)) {
            ++cursor;
            continue;
          }
          CEnumMember member;
          member.Name =
              this->syntax().Tokens.getSpelling(TokenIndex(cursor)).str();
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
          if (cursor < limit && this->syntax()
                                    .Tokens.getToken(TokenIndex(cursor))
                                    .is(TokenKind::Equal)) {
            ++cursor;
            bool negative = false;
            if (cursor < limit && this->syntax()
                                      .Tokens.getToken(TokenIndex(cursor))
                                      .is(TokenKind::Minus)) {
              negative = true;
              ++cursor;
            }
            if (cursor < limit && this->syntax()
                                      .Tokens.getToken(TokenIndex(cursor))
                                      .is(TokenKind::Integer)) {
              llvm::StringRef digits =
                  this->syntax().Tokens.getSpelling(TokenIndex(cursor));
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
          if (cursor < limit && this->syntax()
                                    .Tokens.getToken(TokenIndex(cursor))
                                    .is(TokenKind::Comma))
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
      for (uint32_t i = open + 1; i < limit; ++i) {
        TokenKind kind = this->syntax().Tokens.getToken(TokenIndex(i)).Kind;
        if (kind == TokenKind::LBrace)
          break;
        if (this->syntax().Tokens.getSpelling(TokenIndex(i)) == "packed")
          info.Packed = true;
      }
      std::string output = "typedef ";
      output += info.Union ? "union " : "struct ";
      if (info.Packed)
        output += "__attribute__((packed)) ";
      output += name + " {";
      llvm::StringSet<> fieldNames;
      while (cursor < limit && !this->syntax()
                                    .Tokens.getToken(TokenIndex(cursor))
                                    .is(TokenKind::RBrace)) {
        if (!this->syntax()
                 .Tokens.getToken(TokenIndex(cursor))
                 .is(TokenKind::Identifier)) {
          ++cursor;
          continue;
        }
        CFieldInfo field;
        field.Name =
            this->syntax().Tokens.getSpelling(TokenIndex(cursor)).str();
        ++cursor;
        if (!isValidCName(field.Name)) {
          error(DiagnosticID::err_c_abi, item,
                {"invalid C field name '" + field.Name + "'"});
        } else if (!fieldNames.insert(field.Name).second) {
          error(DiagnosticID::err_duplicate_definition, item, {field.Name});
        }
        if (cursor >= limit || !this->syntax()
                                    .Tokens.getToken(TokenIndex(cursor))
                                    .is(TokenKind::Colon)) {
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
        if (cursor < limit && this->syntax()
                                  .Tokens.getToken(TokenIndex(cursor))
                                  .is(TokenKind::At)) {
          ++cursor;
          unsigned bits = 0;
          if (cursor >= limit ||
              !this->syntax()
                   .Tokens.getToken(TokenIndex(cursor))
                   .is(TokenKind::Integer) ||
              this->syntax()
                  .Tokens.getSpelling(TokenIndex(cursor))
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
        if (cursor < limit && this->syntax()
                                  .Tokens.getToken(TokenIndex(cursor))
                                  .is(TokenKind::Comma))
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

llvm::Error Sema::Impl::validateCGlobalType(semir::TypeId type, NodeId node) {
  (void)node;
  llvm::LLVMContext context;
  llvm::DenseMap<uint32_t, llvm::Type *> cache;
  llvm::DenseSet<uint32_t> active;
  std::string typeError;
  llvm::Type *llvmType =
      getCDataLLVMType(type, context, cache, active, typeError);
  if (!llvmType)
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        typeError.empty() ? "C global type is not representable in C"
                          : typeError);
  if (llvmType->isVoidTy() || llvmType->isFunctionTy() ||
      llvmType->isLabelTy() || llvmType->isTokenTy() ||
      llvmType->isMetadataTy() || llvmType->isVectorTy())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "C global type is not representable in C");
  if (auto *record = llvm::dyn_cast<llvm::StructType>(llvmType))
    if (record->getNumElements() == 0)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "C global type cannot be an empty struct");
  return llvm::Error::success();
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
      } else {
        context.Widths.push_back(-1);
      }
      return CXVisit_Continue;
    };
    clang_Type_visitFields(ctype, fieldVisitor, &fieldContext);
    if (!fieldContext.Error.empty()) {
      error(DiagnosticID::err_c_abi, info.Node, {fieldContext.Error});
      continue;
    }
    if (fieldContext.Count != info.Fields.size()) {
      error(DiagnosticID::err_c_abi, info.Node,
            {std::string("C declaration '") + info.Name + "' has " +
             llvm::Twine(fieldContext.Count).str() + " fields, but " +
             llvm::Twine(info.Fields.size()).str() + " were declared"});
      continue;
    }
    if (info.Union) {
      bool mismatch = false;
      for (long long offset : fieldContext.Offsets)
        mismatch |= offset != 0;
      if (mismatch)
        error(DiagnosticID::err_c_abi, info.Node,
              {std::string("C union field offset mismatch in '") + info.Name +
               "'"});
      continue;
    }
    if (fieldContext.HasBitField) {
      bool mismatch = false;
      for (size_t i = 0; i != info.Fields.size(); ++i) {
        if (!info.Fields[i].BitWidth)
          continue;
        if (fieldContext.Widths[i] < 0 ||
            *info.Fields[i].BitWidth !=
                static_cast<unsigned>(fieldContext.Widths[i]))
          mismatch = true;
        long long offset = fieldContext.Offsets[i];
        long long width = fieldContext.Widths[i];
        if (offset < 0 || width < 0 || csize < 0 ||
            static_cast<unsigned long long>(offset + width) >
                static_cast<unsigned long long>(csize) * 8)
          mismatch = true;
      }
      if (mismatch)
        error(
            DiagnosticID::err_c_abi, info.Node,
            {std::string("C bitfield layout mismatch in '") + info.Name + "'"});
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

void Sema::Impl::resolveDeferredFunctions() {
  for (const auto &entry : DeferredFunctions) {
    llvm::StringRef name = entry.getKey();
    semir::FunctionId placeholder = entry.getValue();
    auto real = FunctionNames.find(name);
    if (real == FunctionNames.end()) {
      // A skipped C macro was already diagnosed at the call site.
      if (CImporterState && CImporterState->isSkippedMacro(name))
        continue;
      auto location = DeferredLocations.find(placeholder.getRawEncoding());
      error(DiagnosticID::err_unknown_symbol,
            location == DeferredLocations.end() ? TokenIndex()
                                                : location->second,
            {name.str()});
      continue;
    }
    semir::Function &target = Module.Functions[real->second.getRawEncoding()];
    semir::TypeId targetType = target.Type;
    semir::ConstantId replacement =
        Module.Constants.addFunction(targetType, real->second);
    for (semir::Function &function : Module.Functions)
      for (semir::BlockId block : function.Blocks)
        for (semir::InstId instance : Module.Blocks.get(block).Insts) {
          llvm::SmallVector<semir::ValueId, 4> operands(
              Module.Insts.getOperands(instance));
          bool changed = false;
          for (semir::ValueId &operand : operands) {
            const semir::Value &value = Module.Values.get(operand);
            if (value.Kind != semir::ValueKind::Constant)
              continue;
            const semir::Constant &constant =
                Module.Constants.get(semir::ConstantId(value.Data));
            if (constant.Kind == semir::ConstantKind::Function &&
                constant.Data0 == placeholder.getRawEncoding()) {
              operand =
                  Module.Values.add(semir::ValueKind::Constant, targetType,
                                    replacement.getRawEncoding());
              changed = true;
            }
          }
          if (!changed)
            continue;
          Module.Insts.setOperands(instance, operands);
          semir::Inst &inst = Module.Insts.get(instance);
          if (inst.Kind == semir::Opcode::Call ||
              inst.Kind == semir::Opcode::Invoke ||
              inst.Kind == semir::Opcode::CallBr) {
            semir::InstExtra &extra = Module.Insts.getExtra(instance);
            extra.Extra0 = targetType.getRawEncoding();
            extra.Extra1 = static_cast<uint32_t>(operands.size() - 1);
          }
        }
    Module.Functions[placeholder.getRawEncoding()].IsPlaceholder = true;
  }

  llvm::SmallVector<uint32_t, 0> remap(Module.Functions.size(), ~0u);
  llvm::SmallVector<semir::Function, 0> compacted;
  for (size_t i = 0; i != Module.Functions.size(); ++i) {
    if (Module.Functions[i].IsPlaceholder)
      continue;
    remap[i] = static_cast<uint32_t>(compacted.size());
    compacted.push_back(std::move(Module.Functions[i]));
  }
  Module.Functions = std::move(compacted);
  Module.Constants.remapFunctions(remap);
  for (size_t i = 0; i != Module.Blocks.size(); ++i) {
    semir::BlockId block(i);
    semir::FunctionId parent = Module.Blocks.get(block).Parent;
    if (parent.isValid() && parent.getRawEncoding() < remap.size() &&
        remap[parent.getRawEncoding()] != ~0u)
      Module.Blocks.get(block).Parent =
          semir::FunctionId(remap[parent.getRawEncoding()]);
  }
  auto remapFunctionMap = [&](auto &map) {
    for (auto &entry : map) {
      uint32_t index = entry.getValue().getRawEncoding();
      if (index < remap.size() && remap[index] != ~0u)
        entry.setValue(semir::FunctionId(remap[index]));
    }
  };
  remapFunctionMap(FunctionNames);
  remapFunctionMap(TemplateDependencyFunctions);
}

void Sema::Impl::preinstantiateTemplates() {
  for (const FunctionInfo &info : FunctionInfos) {
    if (!info.HasBody || !info.ID.isValid())
      continue;
    uint32_t begin = info.BodyOpen.getRawEncoding() + 1;
    uint32_t end = info.BodyEnd.getRawEncoding();
    for (uint32_t i = begin; i < end; ++i) {
      if (this->syntax().Tokens.getToken(TokenIndex(i)).Kind !=
              TokenKind::GlobalName ||
          i + 1 >= end ||
          this->syntax().Tokens.getToken(TokenIndex(i + 1)).Kind !=
              TokenKind::Less)
        continue;
      std::string name =
          stripSigil(this->syntax().Tokens.getSpelling(TokenIndex(i)));
      if (!hasTemplate(name))
        continue;
      Cursor cursor(this->syntax().Tokens, TokenIndex(i), TokenIndex(end - 1));
      parseTemplateReference(semir::TypeId(), cursor, 0);
      i = cursor.getIndex().getRawEncoding() > i
              ? cursor.getIndex().getRawEncoding() - 1
              : i;
    }
  }
}

void Sema::Impl::prepareGlobals() {
  for (NodeId item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(item) != NodeKind::Global)
      continue;
    if (!isEnabled(item))
      continue;
    Cursor cursor(this->syntax().Tokens,
                  this->syntax().Tree.getTokenIndex(item),
                  this->syntax().Tree.getEndTokenIndex(item));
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
    semir::DLLStorageClass dllStorage = semir::DLLStorageClass::Default;
    bool dsoLocal = false;
    parseLinkageAndVisibility(cursor, linkage, visibility, dllStorage,
                              dsoLocal);
    while (!cursor.atEnd() && !cursor.atKeyword("global") &&
           !cursor.atKeyword("constant"))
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
  for (NodeId item : Parsed.Items) {
    NodeKind kind = this->syntax().Tree.getNodeKind(item);
    if (!isEnabled(item))
      continue;
    if (kind == NodeKind::Alias || kind == NodeKind::IFunc)
      parseGlobal(item);
  }
  // Pre-register global names and types so initializers can refer forward.
  for (NodeId item : Parsed.Items) {
    NodeKind kind = this->syntax().Tree.getNodeKind(item);
    if (!isEnabled(item))
      continue;
    if (kind == NodeKind::Alias || kind == NodeKind::IFunc)
      continue;
    if (kind == NodeKind::Global || kind == NodeKind::Comdat) {
      if (kind == NodeKind::Comdat) {
        Cursor cursor(this->syntax().Tokens,
                      this->syntax().Tree.getTokenIndex(item),
                      this->syntax().Tree.getEndTokenIndex(item));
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
}

void Sema::Impl::parseGlobal(NodeId node) {
  Cursor cursor(this->syntax().Tokens, this->syntax().Tree.getTokenIndex(node),
                this->syntax().Tree.getEndTokenIndex(node));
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
  semir::DLLStorageClass dllStorage = semir::DLLStorageClass::Default;
  bool dsoLocal = false;
  bool isThreadLocal = false;
  semir::TLSModel tlsModel = semir::TLSModel::GeneralDynamic;
  uint8_t unnamedAddr = 0;
  bool externallyInitialized = false;
  unsigned addressSpace = 0;
  bool isDeclaration = false;
  auto parseTLSModel = [&]() {
    isThreadLocal = true;
    cursor.advance();
    if (!cursor.at(TokenKind::LParen))
      return;
    cursor.advance();
    if (cursor.atKeyword("localdynamic"))
      tlsModel = semir::TLSModel::LocalDynamic;
    else if (cursor.atKeyword("initialexec"))
      tlsModel = semir::TLSModel::InitialExec;
    else if (cursor.atKeyword("localexec"))
      tlsModel = semir::TLSModel::LocalExec;
    else
      tlsModel = semir::TLSModel::GeneralDynamic;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RParen))
      cursor.advance();
    cursor.consume(TokenKind::RParen);
  };
  while (!cursor.atEnd()) {
    TokenIndex before = cursor.getIndex();
    if (cursor.atKeyword("external")) {
      isDeclaration = true;
      cursor.advance();
      continue;
    }
    if (cursor.atKeyword("alias") || cursor.atKeyword("ifunc"))
      break;
    parseLinkageAndVisibility(cursor, linkage, visibility, dllStorage,
                              dsoLocal);
    if (cursor.getIndex() != before)
      continue;
    if (cursor.atKeyword("thread_local")) {
      parseTLSModel();
      continue;
    }
    if (cursor.atKeyword("unnamed_addr")) {
      unnamedAddr = 1;
      cursor.advance();
      continue;
    }
    if (cursor.atKeyword("local_unnamed_addr")) {
      unnamedAddr = 2;
      cursor.advance();
      continue;
    }
    if (cursor.atKeyword("externally_initialized")) {
      externallyInitialized = true;
      cursor.advance();
      continue;
    }
    if (cursor.atKeyword("addrspace")) {
      cursor.advance();
      expect(cursor, TokenKind::LParen, "(");
      if (cursor.at(TokenKind::Integer)) {
        uint64_t value = 0;
        cursor.spelling().getAsInteger(10, value);
        addressSpace = static_cast<unsigned>(value);
      }
      cursor.advance();
      expect(cursor, TokenKind::RParen, ")");
      continue;
    }
    break;
  }

  if (cursor.atKeyword("alias") || cursor.atKeyword("ifunc")) {
    if (GlobalNames.count(name) || AliasNames.contains(name)) {
      error(DiagnosticID::err_duplicate_definition, nameIndex, {name});
      return;
    }
    AliasNames.insert(name);
    bool isIFunc = cursor.atKeyword("ifunc");
    if (isIFunc && isThreadLocal)
      error(DiagnosticID::err_invalid_instruction, nameIndex,
            {"ifunc cannot be thread_local"});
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
    alias.DLLStorage = dllStorage;
    alias.IsIFunc = isIFunc;
    alias.IsThreadLocal = isThreadLocal;
    alias.TLS = tlsModel;
    alias.DsoLocal = dsoLocal;
    alias.UnnamedAddr = unnamedAddr;
    if (dllStorage != semir::DLLStorageClass::Default) {
      if (linkage == semir::Linkage::Internal ||
          linkage == semir::Linkage::Private)
        error(DiagnosticID::err_invalid_instruction, nameIndex,
              {"local linkage cannot have a DLL storage class"});
      else if (dllStorage == semir::DLLStorageClass::Import)
        error(DiagnosticID::err_invalid_instruction, nameIndex,
              {"dllimport on an alias is not supported by LLVM 24"});
    }
    while (cursor.consume(TokenKind::Comma)) {
      if (cursor.atKeyword("partition")) {
        cursor.advance();
        alias.Partition = Module.Names.add(parseString(cursor));
      } else if (cursor.at(TokenKind::MetadataName)) {
        if (!isIFunc)
          error(DiagnosticID::err_invalid_instruction, cursor.getIndex(),
                {"metadata attachments are only valid on ifunc"});
        else
          parseMetadataAttachment(cursor, alias.MetadataAttachments);
      } else {
        cursor.advance();
      }
    }
    semir::AliasId aliasId(static_cast<uint32_t>(Module.Aliases.size()));
    Module.Aliases.push_back(alias);
    AliasIds[name] = aliasId;
    (void)aliasId;
    return;
  }

  bool isConstant = false;
  if (cursor.atKeyword("global")) {
    cursor.advance();
  } else if (cursor.atKeyword("constant")) {
    isConstant = true;
    cursor.advance();
  } else {
    error(DiagnosticID::err_expected_token, cursor.getIndex(),
          {"global", cursor.spelling().str()});
    return;
  }

  for (NodeId child : this->syntax().Tree.children(node)) {
    if (this->syntax().Tree.getNodeKind(child) != NodeKind::Type)
      continue;
    Cursor typeCursor(this->syntax().Tokens,
                      this->syntax().Tree.getTokenIndex(child),
                      this->syntax().Tree.getEndTokenIndex(child));
    cursor = Cursor(this->syntax().Tokens, typeCursor.getIndex(),
                    this->syntax().Tree.getEndTokenIndex(node));
    break;
  }
  semir::TypeId type = parseType(cursor);
  validateRuntimeType(type, cursor.getIndex());
  semir::ConstantId init =
      Module.Constants.addSimple(semir::ConstantKind::Zero, type);
  if (!isDeclaration && !cursor.atEnd() && !cursor.at(TokenKind::Comma))
    init = parseConstant(type, cursor);
  else if (!cursor.atEnd() && cursor.at(TokenKind::Comma))
    isDeclaration = true;
  else if (cursor.atEnd())
    isDeclaration = true;

  semir::Global global;
  global.Name = nameId;
  global.Type = type;
  global.Init = init;
  global.Link = linkage;
  global.Vis = visibility;
  global.DLLStorage = dllStorage;
  global.IsConstant = isConstant;
  global.IsDeclaration = isDeclaration;
  global.IsThreadLocal = isThreadLocal;
  global.TLS = tlsModel;
  global.AddressSpace = addressSpace;
  global.DsoLocal = dsoLocal;
  global.ExternallyInitialized = externallyInitialized;
  global.UnnamedAddr = unnamedAddr;
  if (dllStorage != semir::DLLStorageClass::Default) {
    if (linkage == semir::Linkage::Internal ||
        linkage == semir::Linkage::Private)
      error(DiagnosticID::err_invalid_instruction, nameIndex,
            {"local linkage cannot have a DLL storage class"});
    else if (dllStorage == semir::DLLStorageClass::Import && !isDeclaration)
      error(DiagnosticID::err_invalid_instruction, nameIndex,
            {"dllimport requires a global declaration"});
  }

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
      } else if (cursor.atKeyword("partition")) {
        cursor.advance();
        global.Partition = Module.Names.add(parseString(cursor));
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
      } else if (cursor.at(TokenKind::MetadataName)) {
        parseMetadataAttachment(cursor, global.MetadataAttachments);
      } else {
        cursor.advance();
      }
    } else {
      break;
    }
  }

  validateTargetAttributeTargets(global.Attributes, nameIndex);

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
    } else if (llvm::Error typeError = validateCGlobalType(global.Type, node)) {
      error(DiagnosticID::err_c_abi, node,
            {llvm::toString(std::move(typeError))});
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

void Sema::Impl::prepareBuiltinGlobals() {
  if (GlobalNames.count("__FILE__") || FunctionNames.count("__FILE__"))
    return;
  bool referenced = false;
  for (uint32_t index = 0; index < Parsed.Tokens.size(); ++index) {
    TokenIndex tokenIndex(index);
    if (Parsed.Tokens.getToken(tokenIndex).Kind == TokenKind::GlobalName &&
        Parsed.Tokens.getSpelling(tokenIndex) == "@__FILE__") {
      referenced = true;
      break;
    }
  }
  if (!referenced)
    return;
  std::string value = Options.SourceFilename;
  if (value.empty())
    value = Options.ModulePath;
  semir::TypeId i8 = Module.Types.addInteger(8);
  semir::TypeId type = Module.Types.addArray(i8, value.size() + 1);
  semir::Global global;
  global.Name = Module.Names.add("__FILE__");
  global.Type = type;
  global.Init = Module.Constants.addString(type, value);
  global.Link = semir::Linkage::Private;
  global.IsConstant = true;
  global.UnnamedAddr = 2;
  global.Alignment = 1;
  semir::GlobalId id(static_cast<uint32_t>(Module.Globals.size()));
  Module.Globals.push_back(global);
  GlobalNames["__FILE__"] = id;
}

void Sema::Impl::parseTypeBody(NodeId node) {
  Cursor cursor(this->syntax().Tokens, this->syntax().Tree.getTokenIndex(node),
                this->syntax().Tree.getEndTokenIndex(node));
  std::string name = stripSigil(cursor.spelling());
  cursor.advance();
  cursor.consume(TokenKind::Equal);
  if (!cursor.consumeKeyword("type")) {
    error(DiagnosticID::err_expected_token, cursor.getIndex(),
          {"type", cursor.spelling().str()});
    return;
  }
  for (NodeId child : this->syntax().Tree.children(node)) {
    if (this->syntax().Tree.getNodeKind(child) != NodeKind::Type)
      continue;
    cursor =
        Cursor(this->syntax().Tokens, this->syntax().Tree.getTokenIndex(child),
               this->syntax().Tree.getEndTokenIndex(child));
    break;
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
    // A type alias to an existing type. Copy the resolved record so every
    // reference through the alias has the aliased type's kind and layout.
    semir::TypeId alias = parseType(cursor);
    if (alias.isValid()) {
      uint32_t originalName = Module.Types.get(typeId).Data2;
      Module.Types.get(typeId) = Module.Types.get(alias);
      Module.Types.get(typeId).Data2 = originalName;
    }
    return;
  }
  Module.Types.setStructBody(typeId, fields, packed);
}

bool Sema::Impl::sameType(semir::TypeId lhs, semir::TypeId rhs) const {
  if (lhs == rhs)
    return true;
  if (!lhs.isValid() || !rhs.isValid())
    return false;
  const semir::Type &left = Module.Types.get(lhs);
  const semir::Type &right = Module.Types.get(rhs);
  if (left.Kind != right.Kind)
    return false;
  switch (left.Kind) {
  case semir::TypeKind::Void:
  case semir::TypeKind::Label:
  case semir::TypeKind::Token:
  case semir::TypeKind::Metadata:
  case semir::TypeKind::X86AMX:
    return true;
  case semir::TypeKind::Integer:
  case semir::TypeKind::Byte:
  case semir::TypeKind::Float:
    return left.Data0 == right.Data0;
  case semir::TypeKind::Pointer:
    // Pointer types record only the address space.
    return left.Data1 == right.Data1;
  case semir::TypeKind::Array:
  case semir::TypeKind::Vector:
    return left.Data1 == right.Data1 && left.Flags == right.Flags &&
           sameType(semir::TypeId(left.Data0), semir::TypeId(right.Data0));
  case semir::TypeKind::Struct: {
    if (left.Data1 != right.Data1 || left.Flags != right.Flags)
      return false;
    llvm::ArrayRef<semir::TypeId> leftFields =
        Module.Types.getTypeList(left.Data0, left.Data1);
    llvm::ArrayRef<semir::TypeId> rightFields =
        Module.Types.getTypeList(right.Data0, right.Data1);
    for (size_t i = 0; i != leftFields.size(); ++i)
      if (!sameType(leftFields[i], rightFields[i]))
        return false;
    return true;
  }
  case semir::TypeKind::Function: {
    if (left.Data2 != right.Data2 || left.Flags != right.Flags)
      return false;
    if (!sameType(semir::TypeId(left.Data0), semir::TypeId(right.Data0)))
      return false;
    llvm::ArrayRef<semir::TypeId> leftParams =
        Module.Types.getTypeList(left.Data1, left.Data2);
    llvm::ArrayRef<semir::TypeId> rightParams =
        Module.Types.getTypeList(right.Data1, right.Data2);
    for (size_t i = 0; i != leftParams.size(); ++i)
      if (!sameType(leftParams[i], rightParams[i]))
        return false;
    return true;
  }
  case semir::TypeKind::TargetExt: {
    if (Module.Names.get(semir::NameId(left.Data0)) !=
        Module.Names.get(semir::NameId(right.Data0)))
      return false;
    return left.Data1 == right.Data1 && left.Data2 == right.Data2;
  }
  }
  return false;
}

std::string Sema::Impl::dependencyTemplateKey(llvm::StringRef name) {
  return ("\x01" + name).str();
}

bool Sema::Impl::importTemplateDependencyType(llvm::StringRef name) {
  if (!ActiveTemplateModule)
    return false;
  if (TemplateDependencyTypes.count(name))
    return true;
  for (const semir::ExportedType &exported :
       ActiveTemplateModule->ExportedTypes) {
    if (ActiveTemplateModule->Names.get(exported.Name) != name)
      continue;
    TemplateDependencyTypes[name] = importType(
        *ActiveTemplateModule, exported.Type, TemplateTypeImportCache);
    return true;
  }
  return false;
}

bool Sema::Impl::importTemplateDependencyConstant(llvm::StringRef name) {
  if (!ActiveTemplateModule)
    return false;
  if (TemplateDependencyConstants.count(name))
    return true;
  for (const semir::ExportedConstant &exported :
       ActiveTemplateModule->ExportedConstants) {
    if (ActiveTemplateModule->Names.get(exported.Name) != name)
      continue;
    TemplateDependencyConstants[name] =
        importConstant(*ActiveTemplateModule, exported.Value,
                       TemplateConstantImportCache, TemplateTypeImportCache);
    return true;
  }
  return false;
}

bool Sema::Impl::importTemplateDependencyFunction(llvm::StringRef name) {
  if (!ActiveTemplateModule)
    return false;
  if (TemplateDependencyFunctions.count(name))
    return true;
  for (const semir::Function &function : ActiveTemplateModule->Functions) {
    if (ActiveTemplateModule->Names.get(function.Name) != name)
      continue;
    if (function.Link == semir::Linkage::Internal ||
        function.Link == semir::Linkage::Private)
      continue;
    semir::Function declaration;
    declaration.Name = Module.Names.add(name);
    declaration.Type = importType(*ActiveTemplateModule, function.Type,
                                  TemplateTypeImportCache);
    declaration.Link = function.Link;
    declaration.Vis = function.Vis;
    declaration.IsDeclaration = true;
    declaration.IsExternal = true;
    const semir::Type &type = Module.Types.get(declaration.Type);
    llvm::ArrayRef<semir::TypeId> parameters =
        Module.Types.getTypeList(type.Data1, type.Data2);
    for (size_t index = 0; index != parameters.size(); ++index) {
      semir::ValueId value =
          Module.Values.add(semir::ValueKind::Argument, parameters[index],
                            static_cast<uint32_t>(index));
      declaration.Params.push_back(value);
      declaration.ParamNames.push_back(Module.Names.add(
          index < function.ParamNames.size()
              ? ActiveTemplateModule->Names.get(function.ParamNames[index])
              : llvm::StringRef()));
      declaration.ParamAttributes.emplace_back();
    }
    semir::FunctionId id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(declaration);
    TemplateDependencyFunctions[name] = id;
    return true;
  }
  return false;
}

bool Sema::Impl::importTemplateDependencyTemplate(llvm::StringRef name) {
  if (!ActiveTemplateModule)
    return false;
  std::string key = dependencyTemplateKey(name);
  if (TemplateDependencyTemplates.count(key))
    return true;
  for (const semir::MetaItem &item : ActiveTemplateModule->MetaItems) {
    if (item.Kind != semir::MetaItemKind::Template ||
        ActiveTemplateModule->Names.get(item.Name) != name || item.Text.empty())
      continue;
    FileID file = SourceManagerRef.addBuffer(
        ("<template>." + ActiveTemplateModule->ModulePath + "." + name).str(),
        item.Text);
    TokenizedBuffer tokens =
        Lexer::tokenize(SourceManagerRef, file, Diagnostics);
    auto parsed = std::make_unique<ParsedFile>(
        Parser::parseTokens(SourceManagerRef, std::move(tokens), Diagnostics));
    NodeId templateNode;
    for (NodeId node : parsed->Items)
      if (parsed->Tree.getNodeKind(node) == NodeKind::MetaTemplate) {
        templateNode = node;
        break;
      }
    if (!templateNode.isValid())
      return false;
    llvm::StringMap<semir::MetadataId> savedMetadataDefs;
    savedMetadataDefs.swap(MetadataDefs);
    ParsedFile *savedMetadataFile = ActiveFile;
    ActiveFile = parsed.get();
    prepareMetadata();
    ActiveFile = savedMetadataFile;
    llvm::StringMap<semir::MetadataId> templateMetadata;
    templateMetadata.swap(MetadataDefs);
    MetadataDefs.swap(savedMetadataDefs);
    llvm::StringMap<TemplateDef> savedTemplates;
    savedTemplates.swap(Templates);
    ParsedFile *savedFile = ActiveFile;
    const semir::Module *savedModule = ActiveTemplateModule;
    ActiveFile = parsed.get();
    parseTemplateDefinition(templateNode);
    ActiveFile = savedFile;
    ActiveTemplateModule = savedModule;
    if (Templates.empty()) {
      Templates.swap(savedTemplates);
      return false;
    }
    TemplateDef definition = std::move(Templates.begin()->second);
    Templates.swap(savedTemplates);
    definition.File = parsed.get();
    definition.DefiningModule = ActiveTemplateModule->ModulePath;
    definition.SourceModule = ActiveTemplateModule;
    definition.MetadataDefs = std::move(templateMetadata);
    definition.Imported = true;
    ImportedFiles.push_back(std::move(parsed));
    Templates.try_emplace(key, std::move(definition));
    TemplateDependencyTemplates.insert(key);
    return true;
  }
  return false;
}

std::optional<semir::ConstantId>
Sema::Impl::getConstValue(llvm::StringRef name) {
  if (ImportedSymbols.contains(name))
    UsedImportedSymbols.insert(name);
  if (const ConstValue *local = findLocalConst(name))
    return local->Value;
  auto binding = ConstBindings.find(name);
  if (binding != ConstBindings.end())
    return binding->second;
  auto it = ConstValues.find(name);
  if (it != ConstValues.end())
    return it->second.Value;
  auto dependency = TemplateDependencyConstants.find(name);
  if (dependency != TemplateDependencyConstants.end())
    return dependency->second;
  if (importTemplateDependencyConstant(name))
    return TemplateDependencyConstants[name];
  return std::nullopt;
}

void Sema::Impl::prepareConstants() {
  for (NodeId item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(item) != NodeKind::MetaConst)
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
  case semir::TypeKind::Byte:
    result = Module.Types.addByte(record.Data0);
    break;
  case semir::TypeKind::X86AMX:
    result = Module.Types.addX86AMX();
    break;
  case semir::TypeKind::Float:
    result = Module.Types.addFloat(static_cast<semir::FloatKind>(record.Data0));
    break;
  case semir::TypeKind::Pointer:
    result = Module.Types.addPointer(record.Data1);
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
      semir::NameId sourceModule = source.Types.getStructModule(type);
      llvm::StringRef moduleName = sourceModule.isValid()
                                       ? source.Names.get(sourceModule)
                                       : llvm::StringRef(source.ModulePath);
      if (!moduleName.empty())
        Module.Types.setStructModule(result, Module.Names.add(moduleName));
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
  case semir::TypeKind::TargetExt: {
    llvm::SmallVector<semir::TypeId, 0> parameters;
    for (semir::TypeId parameter :
         source.Types.getTypeList(record.Data1, record.Data2))
      parameters.push_back(importType(source, parameter, cache));
    llvm::SmallVector<uint32_t, 0> integers;
    for (uint32_t value : source.Types.getTargetExtIntegers(type))
      integers.push_back(value);
    result = Module.Types.addTargetExt(
        Module.Names.add(source.Names.get(semir::NameId(record.Data0))),
        parameters, integers);
    break;
  }
  }
  cache[type.getRawEncoding()] = result;
  return result;
}

semir::ConstantId
Sema::Impl::importConstant(const semir::Module &source,
                           semir::ConstantId constant,
                           llvm::DenseMap<uint32_t, semir::ConstantId> &cache,
                           llvm::DenseMap<uint32_t, semir::TypeId> &typeCache) {
  if (!constant.isValid())
    return {};
  auto cached = cache.find(constant.getRawEncoding());
  if (cached != cache.end())
    return cached->second;
  const semir::Constant &record = source.Constants.get(constant);
  semir::TypeId type = importType(source, record.Type, typeCache);
  semir::ConstantId result;
  switch (record.Kind) {
  case semir::ConstantKind::Integer:
    result = Module.Constants.addInteger(type,
                                         source.Constants.getInteger(constant));
    break;
  case semir::ConstantKind::Float:
    result =
        Module.Constants.addFloat(type, source.Constants.getFloat(constant));
    break;
  case semir::ConstantKind::Null:
  case semir::ConstantKind::Zero:
  case semir::ConstantKind::Undef:
  case semir::ConstantKind::Poison:
  case semir::ConstantKind::TokenNone:
    result = Module.Constants.addSimple(record.Kind, type);
    break;
  case semir::ConstantKind::String:
    result =
        Module.Constants.addString(type, source.Constants.getString(constant));
    break;
  case semir::ConstantKind::List:
  case semir::ConstantKind::Splat:
  case semir::ConstantKind::Array:
  case semir::ConstantKind::Struct:
  case semir::ConstantKind::Vector: {
    llvm::SmallVector<semir::ConstantId, 0> elements;
    for (semir::ConstantId element : source.Constants.getElements(constant))
      elements.push_back(importConstant(source, element, cache, typeCache));
    result = Module.Constants.addAggregate(record.Kind, type, elements);
    break;
  }
  case semir::ConstantKind::Global: {
    const semir::Global &global = source.Globals[record.Data0];
    auto found = GlobalNames.find(source.Names.get(global.Name));
    if (found == GlobalNames.end()) {
      result = Module.Constants.addSimple(semir::ConstantKind::Undef, type);
      break;
    }
    result = Module.Constants.addGlobal(type, found->second);
    break;
  }
  case semir::ConstantKind::Function: {
    const semir::Function &function = source.Functions[record.Data0];
    auto found = FunctionNames.find(source.Names.get(function.Name));
    if (found == FunctionNames.end()) {
      result = Module.Constants.addSimple(semir::ConstantKind::Undef, type);
      break;
    }
    result = Module.Constants.addFunction(type, found->second);
    break;
  }
  case semir::ConstantKind::Alias:
  case semir::ConstantKind::BlockAddress:
    result = Module.Constants.addSimple(semir::ConstantKind::Undef, type);
    break;
  case semir::ConstantKind::InlineAsm:
    result = Module.Constants.addInlineAsm(
        type, source.Constants.getString(constant),
        source.Constants.getInlineAsmConstraints(constant),
        (record.Data2 & 1) != 0);
    break;
  case semir::ConstantKind::Expr: {
    llvm::SmallVector<semir::ConstantId, 0> operands;
    for (semir::ConstantId operand : source.Constants.getElements(constant))
      operands.push_back(importConstant(source, operand, cache, typeCache));
    result = Module.Constants.addExpr(type, record.Data0, operands);
    Module.Constants.get(result).Data3 = record.Data3;
    Module.Constants.get(result).Data4 = record.Data4;
    Module.Constants.get(result).HasRange = record.HasRange;
    Module.Constants.get(result).RangeStart = record.RangeStart;
    Module.Constants.get(result).RangeEnd = record.RangeEnd;
    break;
  }
  }
  cache[constant.getRawEncoding()] = result;
  return result;
}

void Sema::Impl::importDeclarations() {
  llvm::StringMap<std::pair<semir::FunctionId, std::string>> importedFunctions;
  llvm::StringMap<std::pair<semir::GlobalId, std::string>> importedGlobals;
  for (ImportedModule &import : Options.ImportedModules) {
    if (!import.Module)
      continue;
    bool isLibcPackage =
        llvm::StringRef(import.Path).starts_with("pllvm.libc.");
    llvm::DenseMap<uint32_t, semir::TypeId> typeCache;
    llvm::DenseMap<uint32_t, semir::ConstantId> constantCache;
    const semir::Module &source = *import.Module;
    auto importAttribute = [&](semir::AttributeId id) {
      const semir::Attribute &attribute = source.Attributes.get(id);
      semir::Attribute copy;
      copy.Kind = attribute.Kind;
      copy.Name = Module.Names.add(source.Names.get(attribute.Name));
      copy.Value = attribute.Value;
      if (attribute.Type.isValid())
        copy.Type = importType(source, attribute.Type, typeCache);
      copy.Values = attribute.Values;
      for (semir::TypeId type : attribute.Types)
        copy.Types.push_back(importType(source, type, typeCache));
      copy.Data0 = attribute.Data0;
      copy.Data1 = attribute.Data1;
      if (attribute.Text.isValid())
        copy.Text = Module.Names.add(source.Names.get(attribute.Text));
      return Module.Attributes.add(copy);
    };
    llvm::StringSet<> selectedNames;
    auto reportCollision = [&](llvm::StringRef name) {
      Diagnostics.report(DiagnosticID::err_import_collision, import.Location,
                         {name.str()});
    };

    auto exposeName = [&](llvm::StringRef sourceName) -> std::string {
      for (const auto &selected : import.Selected)
        if (selected.first == sourceName)
          return selected.second.empty() ? selected.first : selected.second;
      return import.Selected.empty() ? sourceName.str() : std::string();
    };
    auto registerType = [&](llvm::StringRef key, semir::TypeId type) {
      if (key.empty())
        return;
      if (NamedTypes.count(key)) {
        if (NamedTypes.lookup(key) != type)
          reportCollision(key);
        return;
      }
      NamedTypes.try_emplace(key, type);
    };
    auto registerConstant = [&](llvm::StringRef key, ConstValue value) {
      if (key.empty())
        return;
      auto existing = ConstValues.find(key);
      if (existing != ConstValues.end()) {
        if (existing->second.Value != value.Value)
          reportCollision(key);
        return;
      }
      ConstValues.try_emplace(key, value);
    };
    for (const semir::ExportedType &exported : source.ExportedTypes) {
      llvm::StringRef sourceName = source.Names.get(exported.Name);
      std::string name = exposeName(sourceName);
      if (name.empty())
        continue;
      if (!import.Selected.empty()) {
        selectedNames.insert(sourceName);
        ImportedSymbols.insert(name);
      }
      semir::TypeId imported = importType(source, exported.Type, typeCache);
      registerType(name, imported);
      if (import.Selected.empty())
        import.ExposedNames.push_back(name);
      if (!import.Path.empty())
        registerType(import.Path + "." + sourceName.str(), imported);
      if (!import.Alias.empty())
        registerType(import.Alias + "." + sourceName.str(), imported);
    }
    for (const semir::ExportedConstant &exported : source.ExportedConstants) {
      llvm::StringRef sourceName = source.Names.get(exported.Name);
      std::string name = exposeName(sourceName);
      if (name.empty())
        continue;
      if (!import.Selected.empty()) {
        selectedNames.insert(sourceName);
        ImportedSymbols.insert(name);
      }
      ConstValue value{
          importType(source, exported.Type, typeCache),
          importConstant(source, exported.Value, constantCache, typeCache)};
      registerConstant(name, value);
      if (import.Selected.empty())
        import.ExposedNames.push_back(name);
      if (!import.Path.empty())
        registerConstant(import.Path + "." + sourceName.str(), value);
      if (!import.Alias.empty())
        registerConstant(import.Alias + "." + sourceName.str(), value);
    }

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
        if (import.Selected.empty() && key == localName)
          import.ExposedNames.push_back(key.str());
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
        if (import.Selected.empty() && key == localName)
          import.ExposedNames.push_back(key.str());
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
        declaration.Link = function.Link;
        declaration.Vis = function.Vis;
        declaration.DLLStorage = function.DLLStorage;
        declaration.CC = function.CC;
        declaration.DsoLocal = function.DsoLocal;
        declaration.UnnamedAddr = function.UnnamedAddr;
        declaration.IsDeclaration = true;
        declaration.IsExternal = function.IsDeclaration;
        declaration.IsImported = true;
        declaration.AddressSpace = function.AddressSpace;
        auto importName = [&](semir::NameId name) {
          return name.isValid() ? Module.Names.add(source.Names.get(name))
                                : semir::NameId();
        };
        declaration.Partition = importName(function.Partition);
        declaration.Section = importName(function.Section);
        declaration.Comdat = importName(function.Comdat);
        declaration.GC = importName(function.GC);
        declaration.Personality = importName(function.Personality);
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
        declaration.Vis = global.Vis;
        declaration.IsConstant = global.IsConstant;
        declaration.IsThreadLocal = global.IsThreadLocal;
        declaration.TLS = global.TLS;
        declaration.DsoLocal = global.DsoLocal;
        declaration.UnnamedAddr = global.UnnamedAddr;
        declaration.ExternallyInitialized = global.ExternallyInitialized;
        declaration.Alignment = global.Alignment;
        declaration.AddressSpace = global.AddressSpace;
        if (global.Section.isValid())
          declaration.Section =
              Module.Names.add(source.Names.get(global.Section));
        if (global.Partition.isValid())
          declaration.Partition =
              Module.Names.add(source.Names.get(global.Partition));
        if (global.Comdat.isValid())
          declaration.Comdat =
              Module.Names.add(source.Names.get(global.Comdat));
        declaration.IsDeclaration = true;
        declaration.IsImported = true;
        id = semir::GlobalId(static_cast<uint32_t>(Module.Globals.size()));
        Module.Globals.push_back(declaration);
        importedGlobals[name] = {id, import.Path};
      }
      registerGlobal(name, localName, id);
    }
    for (const semir::Comdat &comdat : source.Comdats) {
      llvm::StringRef name = source.Names.get(comdat.Name);
      bool exists = false;
      for (const semir::Comdat &existing : Module.Comdats)
        if (Module.Names.get(existing.Name) == name) {
          exists = true;
          break;
        }
      if (exists)
        continue;
      Module.Comdats.push_back(
          {Module.Names.add(name),
           Module.Names.add(source.Names.get(comdat.Kind))});
    }
    for (const semir::Alias &alias : source.Aliases) {
      if (alias.IsImported || alias.Link == semir::Linkage::Internal ||
          alias.Link == semir::Linkage::Private)
        continue;
      llvm::StringRef name = source.Names.get(alias.Name);
      if (name.empty())
        continue;
      std::string localName = exposeName(name);
      if (localName.empty())
        continue;
      if (!import.Selected.empty())
        selectedNames.insert(name);
      semir::TypeId type = importType(source, alias.Type, typeCache);
      auto importName = [&](semir::NameId sourceName) {
        return sourceName.isValid()
                   ? Module.Names.add(source.Names.get(sourceName))
                   : semir::NameId();
      };
      // LLVM aliases must point to a definition, so an imported alias is
      // represented as an external declaration of the aliased symbol. The
      // definition, including the alias, comes from the dependency object.
      if (Module.Types.get(type).Kind == semir::TypeKind::Function) {
        auto existing = importedFunctions.find(name);
        if (existing != importedFunctions.end()) {
          if (existing->second.second != import.Path)
            reportCollision(name);
          else
            registerFunction(name, localName, existing->second.first);
          continue;
        }
        semir::Function declaration;
        declaration.Name = Module.Names.add(localName);
        declaration.Type = type;
        declaration.Link = semir::Linkage::External;
        declaration.Vis = alias.Vis;
        declaration.DLLStorage = alias.DLLStorage;
        declaration.IsDeclaration = true;
        declaration.IsExternal = true;
        declaration.IsImported = true;
        declaration.DsoLocal = alias.DsoLocal;
        declaration.UnnamedAddr = alias.UnnamedAddr;
        declaration.Partition = importName(alias.Partition);
        semir::FunctionId id(static_cast<uint32_t>(Module.Functions.size()));
        Module.Functions.push_back(std::move(declaration));
        importedFunctions[name] = {id, import.Path};
        registerFunction(name, localName, id);
      } else {
        auto existing = importedGlobals.find(name);
        if (existing != importedGlobals.end()) {
          if (existing->second.second != import.Path)
            reportCollision(name);
          else
            registerGlobal(name, localName, existing->second.first);
          continue;
        }
        semir::Global declaration;
        declaration.Name = Module.Names.add(localName);
        declaration.Type = type;
        declaration.Init =
            Module.Constants.addSimple(semir::ConstantKind::Zero, type);
        declaration.Link = semir::Linkage::External;
        declaration.Vis = alias.Vis;
        declaration.DLLStorage = alias.DLLStorage;
        declaration.IsDeclaration = true;
        declaration.IsImported = true;
        declaration.IsThreadLocal = alias.IsThreadLocal;
        declaration.TLS = alias.TLS;
        declaration.DsoLocal = alias.DsoLocal;
        declaration.UnnamedAddr = alias.UnnamedAddr;
        declaration.Partition = importName(alias.Partition);
        semir::GlobalId id(static_cast<uint32_t>(Module.Globals.size()));
        Module.Globals.push_back(std::move(declaration));
        importedGlobals[name] = {id, import.Path};
        registerGlobal(name, localName, id);
      }
    }

    for (const auto &selected : import.Selected) {
      if (selectedNames.contains(selected.first))
        continue;
      bool isMeta = false;
      if (import.Meta) {
        isMeta = import.Meta->MetaFunctions.contains(selected.first) ||
                 import.Meta->ProcMacros.contains(selected.first);
      }
      if (!isMeta && import.Module) {
        for (const semir::MetaItem &item : import.Module->MetaItems) {
          if (import.Module->Names.get(item.Name) != selected.first)
            continue;
          if (item.Kind == semir::MetaItemKind::Macro ||
              item.Kind == semir::MetaItemKind::Template ||
              item.Kind == semir::MetaItemKind::MetaFunction ||
              item.Kind == semir::MetaItemKind::ProcMacro) {
            isMeta = true;
            break;
          }
        }
      }
      if (!isMeta)
        Diagnostics.report(DiagnosticID::err_import_name_not_found,
                           import.Location, {import.Path, selected.first});
    }
  }
}

void Sema::Impl::importCHeaders() {
  for (NodeId item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(item) != NodeKind::MetaImportC)
      continue;
    if (!isEnabled(item))
      continue;
    Cursor cursor(this->syntax().Tokens,
                  this->syntax().Tree.getTokenIndex(item),
                  this->syntax().Tree.getEndTokenIndex(item));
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
    getCImporter().importHeaders(headers, nameSpace);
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
    auto hasTargetExt = [&](semir::TypeId type) {
      return Module.Types.get(type).Kind == semir::TypeKind::TargetExt;
    };
    bool targetExt = hasTargetExt(returnType);
    for (semir::TypeId param : params)
      targetExt |= hasTargetExt(param);
    if (targetExt) {
      Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                         {"C export does not support target extension types"});
      continue;
    }
    codegen::CImporter &importer = getCImporter();
    bool aggregate = importer.isCAbiAggregate(returnType);
    for (semir::TypeId param : params)
      aggregate |= importer.isCAbiAggregate(param);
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
          importer.makeCAbiExtensionAttribute(returnType);
      if (returnExtension.isValid())
        function.ReturnAttributes.push_back(returnExtension);
      for (size_t i = 0; i != params.size(); ++i) {
        semir::AttributeId extension =
            importer.makeCAbiExtensionAttribute(params[i]);
        if (!extension.isValid())
          continue;
        if (function.ParamAttributes.size() <= i)
          function.ParamAttributes.resize(params.size());
        function.ParamAttributes[i].push_back(extension);
      }
      continue;
    }
    codegen::CAbiInfo returnAbi;
    llvm::SmallVector<codegen::CAbiInfo, 0> parameterAbi;
    if (!importer.classifyCAbiSignature(returnType, params, returnAbi,
                                        parameterAbi))
      continue;
    importer.createCExportWrapper(info.ID, parameterAbi, returnAbi);
  }
}

bool Sema::Impl::parseMetaArgument(Cursor &cursor, meta::Value &value) {
  if (cursor.atEnd())
    return false;
  semir::TypeId declaredType;
  llvm::StringRef declaredName;
  if (cursor.at(TokenKind::Identifier) && cursor.spelling() == "type") {
    cursor.advance();
    semir::TypeId type = parseType(cursor);
    value = meta::Value::handle(meta::ValueKind::Type, type.getRawEncoding());
    return true;
  }
  if (cursor.at(TokenKind::Identifier) && cursor.spelling() == "symbol") {
    cursor.advance();
    if (cursor.at(TokenKind::GlobalName) || cursor.at(TokenKind::LocalName)) {
      value = meta::Value::text(meta::ValueKind::Symbol,
                                stripSigil(cursor.spelling()));
      cursor.advance();
      return true;
    }
    return false;
  }
  if (cursor.at(TokenKind::Identifier) &&
      (isTypeKeyword(cursor.spelling()) ||
       isIntegerTypeName(cursor.spelling()) ||
       isFloatTypeName(cursor.spelling()) || cursor.spelling() == "str" ||
       cursor.spelling() == "string")) {
    declaredName = cursor.spelling();
    declaredType = parseType(cursor);
    if (cursor.at(TokenKind::Comma) || cursor.at(TokenKind::RParen) ||
        cursor.atEnd()) {
      value = meta::Value::handle(meta::ValueKind::Type,
                                  declaredType.getRawEncoding());
      return true;
    }
  }
  if (cursor.at(TokenKind::Integer)) {
    llvm::StringRef text = cursor.spelling();
    bool negative = false;
    unsigned radix = 10;
    if (text.starts_with("0x") || text.starts_with("0X")) {
      text = text.drop_front(2);
      radix = 16;
    }
    unsigned bits = 64;
    if (declaredType.isValid()) {
      const semir::Type &type = Module.Types.get(declaredType);
      if (type.Kind == semir::TypeKind::Integer ||
          type.Kind == semir::TypeKind::Byte)
        bits = type.Data0;
    }
    llvm::APInt integer(bits, text, radix);
    if (negative)
      integer = -integer;
    cursor.advance();
    value = meta::Value::integer(std::move(integer));
    return true;
  }
  if (cursor.at(TokenKind::Float) || cursor.at(TokenKind::Integer)) {
    const llvm::fltSemantics *semantics = &llvm::APFloat::IEEEdouble();
    llvm::StringRef name = declaredName;
    if (name == "float")
      semantics = &llvm::APFloat::IEEEsingle();
    else if (name == "half")
      semantics = &llvm::APFloat::IEEEhalf();
    else if (name == "bfloat")
      semantics = &llvm::APFloat::BFloat();
    else if (name == "x86_fp80")
      semantics = &llvm::APFloat::x87DoubleExtended();
    else if (name == "fp128")
      semantics = &llvm::APFloat::IEEEquad();
    else if (name == "ppc_fp128")
      semantics = &llvm::APFloat::PPCDoubleDouble();
    llvm::APFloat floating(*semantics);
    llvm::StringRef text = cursor.spelling();
    cursor.advance();
    auto status =
        floating.convertFromString(text, llvm::APFloat::rmNearestTiesToEven);
    if (!status) {
      llvm::consumeError(status.takeError());
      return false;
    }
    value = meta::Value::floating(std::move(floating));
    return true;
  }
  if (cursor.at(TokenKind::String) || cursor.at(TokenKind::CString)) {
    value =
        meta::Value::text(meta::ValueKind::String, unquote(cursor.spelling()));
    cursor.advance();
    return true;
  }
  if (cursor.at(TokenKind::MetaName)) {
    std::string name = stripSigil(cursor.spelling());
    cursor.advance();
    auto constant = findMetaConstantValue(name);
    if (!constant)
      return false;
    value = *constant;
    return true;
  }
  if (cursor.at(TokenKind::GlobalName) &&
      cursor.peek(1).Kind == TokenKind::LParen) {
    std::string functionName = stripSigil(cursor.spelling());
    TokenIndex callLocation = cursor.getIndex();
    cursor.advance();
    llvm::SmallVector<meta::Value, 4> arguments;
    if (!parseMetaArguments(cursor, arguments))
      return false;
    auto result =
        evaluateMetaFunctionValue(functionName, arguments, callLocation);
    if (!result) {
      llvm::consumeError(result.takeError());
      return false;
    }
    value = *result;
    return true;
  }
  return false;
}

bool Sema::Impl::parseMetaArguments(
    Cursor &cursor, llvm::SmallVectorImpl<meta::Value> &arguments) {
  if (!cursor.consume(TokenKind::LParen))
    return false;
  while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
    meta::Value argument;
    if (!parseMetaArgument(cursor, argument))
      return false;
    arguments.push_back(std::move(argument));
    if (!cursor.consume(TokenKind::Comma))
      break;
  }
  return cursor.consume(TokenKind::RParen);
}

bool Sema::Impl::isCompileTimeOnlyType(semir::TypeId type) const {
  if (!type.isValid())
    return false;
  const semir::Type &record = Module.Types.get(type);
  if (record.Kind == semir::TypeKind::TargetExt) {
    llvm::StringRef name = Module.Names.get(semir::NameId(record.Data0));
    if (name == "str" || name == "list")
      return true;
  }
  if (record.Kind == semir::TypeKind::Struct)
    for (semir::TypeId field :
         Module.Types.getTypeList(record.Data0, record.Data1))
      if (isCompileTimeOnlyType(field))
        return true;
  if (record.Kind == semir::TypeKind::Array ||
      record.Kind == semir::TypeKind::Vector)
    return isCompileTimeOnlyType(semir::TypeId(record.Data0));
  if (record.Kind == semir::TypeKind::Function) {
    if (isCompileTimeOnlyType(semir::TypeId(record.Data0)))
      return true;
    for (semir::TypeId parameter :
         Module.Types.getTypeList(record.Data1, record.Data2))
      if (isCompileTimeOnlyType(parameter))
        return true;
  }
  return false;
}

void Sema::Impl::validateRuntimeType(semir::TypeId type, TokenIndex location) {
  if (!isCompileTimeOnlyType(type))
    return;
  llvm::StringRef name = "str/list";
  const semir::Type &record = Module.Types.get(type);
  if (record.Kind == semir::TypeKind::TargetExt)
    name = Module.Names.get(semir::NameId(record.Data0));
  error(DiagnosticID::err_compile_time_type, location, {name.str()});
}

llvm::Expected<meta::Value>
Sema::Impl::evaluateInlineMetaBlock(TokenIndex open, TokenIndex close,
                                    semir::TypeId resultType) {
  meta::FunctionDefinition function;
  function.Name = "<inline meta block>";
  function.Tokens = &this->syntax().Tokens;
  function.BodyOpen = open;
  function.BodyClose = close;
  const semir::Type &type = Module.Types.get(resultType);
  if (type.Kind == semir::TypeKind::Integer) {
    function.ReturnKind = meta::ValueKind::Integer;
    function.ReturnBits = type.Data0;
  } else if (type.Kind == semir::TypeKind::Float) {
    function.ReturnKind = meta::ValueKind::Float;
  } else if (type.Kind == semir::TypeKind::TargetExt &&
             Module.Names.get(semir::NameId(type.Data0)) == "str") {
    function.ReturnKind = meta::ValueKind::String;
  }
  CompileTimeRuntime runtime(*this, false);
  meta::Engine engine(runtime, Diagnostics);
  return engine.execute(function, {});
}

semir::ConstantId Sema::Impl::materializeMetaConstant(semir::TypeId type,
                                                      const meta::Value &value,
                                                      TokenIndex location) {
  const semir::Type &record = Module.Types.get(type);
  if (record.Kind == semir::TypeKind::Integer) {
    if (value.Kind != meta::ValueKind::Integer) {
      error(DiagnosticID::err_meta_type, location, {"integer meta value"});
      return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
    }
    return Module.Constants.addInteger(type,
                                       value.Integer.sextOrTrunc(record.Data0));
  }
  if (record.Kind == semir::TypeKind::Byte) {
    if (value.Kind != meta::ValueKind::Integer) {
      error(DiagnosticID::err_meta_type, location, {"byte meta value"});
      return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
    }
    return Module.Constants.addInteger(type,
                                       value.Integer.sextOrTrunc(record.Data0));
  }
  if (record.Kind == semir::TypeKind::Float) {
    if (value.Kind == meta::ValueKind::Float)
      return Module.Constants.addFloat(type, value.Float);
    if (value.Kind == meta::ValueKind::Integer) {
      llvm::APFloat floating(
          getFloatSemantics(static_cast<semir::FloatKind>(record.Data0)));
      floating.convertFromAPInt(value.Integer, false,
                                llvm::APFloat::rmNearestTiesToEven);
      return Module.Constants.addFloat(type, floating);
    }
    error(DiagnosticID::err_meta_type, location, {"floating-point meta value"});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
  }
  if (record.Kind == semir::TypeKind::TargetExt) {
    llvm::StringRef name = Module.Names.get(semir::NameId(record.Data0));
    if (name == "str" && value.Kind == meta::ValueKind::String)
      return Module.Constants.addString(type, value.Text);
    if (name == "list" && (value.Kind == meta::ValueKind::List ||
                           value.Kind == meta::ValueKind::Aggregate)) {
      llvm::ArrayRef<semir::TypeId> parameters =
          Module.Types.getTypeList(record.Data1, record.Data2);
      semir::TypeId elementType =
          parameters.empty() ? Module.VoidType : parameters.front();
      llvm::SmallVector<semir::ConstantId, 0> elements;
      for (const meta::Value &element : value.Elements)
        elements.push_back(
            materializeMetaConstant(elementType, element, location));
      return Module.Constants.addAggregate(semir::ConstantKind::List, type,
                                           elements);
    }
  }
  error(DiagnosticID::err_meta_type, location, {"scalar meta value"});
  return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
}

const Sema::Impl::ConstValue *
Sema::Impl::findLocalConst(llvm::StringRef name) const {
  for (auto it = LocalConstScopes.rbegin(); it != LocalConstScopes.rend();
       ++it) {
    auto found = it->Values.find(name);
    if (found != it->Values.end())
      return &found->second;
  }
  return nullptr;
}

void Sema::Impl::storeConstant(llvm::StringRef name, ConstValue value,
                               TokenIndex location) {
  if (!LocalConstScopes.empty()) {
    auto &scope = LocalConstScopes.back().Values;
    if (scope.count(name)) {
      error(DiagnosticID::err_duplicate_definition, location, {name.str()});
      return;
    }
    scope[name] = std::move(value);
    return;
  }
  if (ConstValues.count(name)) {
    error(DiagnosticID::err_duplicate_definition, location, {name.str()});
    return;
  }
  ConstValues[name] = std::move(value);
  if (InstantiationDepth == 0)
    Module.ExportedConstants.push_back({Module.Names.add(name),
                                        ConstValues[name].Type,
                                        ConstValues[name].Value});
}

void Sema::Impl::parseConst(NodeId node) {
  Cursor cursor(this->syntax().Tokens, this->syntax().Tree.getTokenIndex(node),
                this->syntax().Tree.getEndTokenIndex(node));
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
  semir::TypeKind typeKind = typeRecord.Kind;
  unsigned typeData0 = typeRecord.Data0;
  if (cursor.atKeyword("meta") && cursor.peek(1).Kind == TokenKind::LBrace) {
    TokenIndex open = cursor.peekIndex(1);
    unsigned depth = 0;
    TokenIndex close = open;
    for (uint32_t i = open.getRawEncoding(); i < this->syntax().Tokens.size();
         ++i) {
      TokenKind kind = this->syntax().Tokens.getToken(TokenIndex(i)).Kind;
      if (kind == TokenKind::LBrace)
        ++depth;
      else if (kind == TokenKind::RBrace) {
        if (--depth == 0) {
          close = TokenIndex(i);
          break;
        }
      }
    }
    auto evaluated = evaluateInlineMetaBlock(open, close, type);
    if (!evaluated) {
      std::string message = llvm::toString(evaluated.takeError());
      error(DiagnosticID::err_meta_diagnostic, nameIndex, {message});
      value = Module.Constants.addSimple(semir::ConstantKind::Undef, type);
    } else {
      value = materializeMetaConstant(type, *evaluated, nameIndex);
    }
    storeConstant(name, ConstValue{type, value}, nameIndex);
    return;
  }
  if (typeKind == semir::TypeKind::TargetExt &&
      Module.Names.get(semir::NameId(typeData0)) == "list") {
    llvm::ArrayRef<semir::TypeId> parameters =
        Module.Types.getTypeList(typeRecord.Data1, typeRecord.Data2);
    semir::TypeId elementType =
        parameters.empty() ? Module.VoidType : parameters.front();
    if (!parameters.empty()) {
      if (!cursor.consume(TokenKind::LBracket)) {
        error(DiagnosticID::err_expected_token, cursor.getIndex(),
              {"[", cursor.spelling().str()});
      } else {
        llvm::SmallVector<semir::ConstantId, 0> elements;
        while (!cursor.atEnd() && !cursor.at(TokenKind::RBracket)) {
          elements.push_back(parseConstant(elementType, cursor));
          if (!cursor.consume(TokenKind::Comma))
            break;
        }
        cursor.consume(TokenKind::RBracket);
        value = Module.Constants.addAggregate(semir::ConstantKind::List, type,
                                              elements);
        storeConstant(name, ConstValue{type, value}, nameIndex);
        return;
      }
    }
  }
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
      if (helper) {
        result = llvm::APInt(64, number);
        value =
            Module.Constants.addInteger(type, result->sextOrTrunc(typeData0));
        storeConstant(name, ConstValue{type, value}, nameIndex);
        return;
      }
    } else {
      cursor.advance();
      llvm::SmallVector<meta::Value, 4> arguments;
      bool parsed = parseMetaArguments(cursor, arguments);
      auto evaluated =
          parsed ? callCompileTime(functionName, arguments, callLocation, false)
                 : llvm::Expected<meta::Value>(llvm::createStringError(
                       llvm::inconvertibleErrorCode(),
                       "malformed meta call arguments"));
      if (!evaluated) {
        std::string message = llvm::toString(evaluated.takeError());
        error(DiagnosticID::err_meta_diagnostic, callLocation, {message});
        value = Module.Constants.addSimple(semir::ConstantKind::Undef, type);
      } else if (typeKind == semir::TypeKind::Integer) {
        if (evaluated->Kind != meta::ValueKind::Integer) {
          error(DiagnosticID::err_meta_type, callLocation,
                {"integer meta function result", functionName});
          value = Module.Constants.addSimple(semir::ConstantKind::Undef, type);
        } else {
          value = Module.Constants.addInteger(
              type, evaluated->Integer.sextOrTrunc(typeData0));
        }
      } else if (typeKind == semir::TypeKind::Float) {
        if (evaluated->Kind == meta::ValueKind::Float) {
          value = Module.Constants.addFloat(type, evaluated->Float);
        } else if (evaluated->Kind == meta::ValueKind::Integer) {
          llvm::APFloat floating(getFloatSemantics(
              static_cast<semir::FloatKind>(Module.Types.get(type).Data0)));
          floating.convertFromAPInt(evaluated->Integer, false,
                                    llvm::APFloat::rmNearestTiesToEven);
          value = Module.Constants.addFloat(type, floating);
        } else {
          error(DiagnosticID::err_meta_type, callLocation,
                {"floating-point meta function result", functionName});
          value = Module.Constants.addSimple(semir::ConstantKind::Undef, type);
        }
      } else if (typeKind == semir::TypeKind::TargetExt &&
                 Module.Names.get(semir::NameId(typeData0)) == "str") {
        if (evaluated->Kind == meta::ValueKind::String) {
          value = Module.Constants.addString(type, evaluated->Text);
        } else {
          error(DiagnosticID::err_meta_type, callLocation,
                {"string meta function result", functionName});
          value = Module.Constants.addSimple(semir::ConstantKind::Undef, type);
        }
      } else {
        error(DiagnosticID::err_meta_type, callLocation,
              {"scalar meta function result", functionName});
        value = Module.Constants.addSimple(semir::ConstantKind::Undef, type);
      }
    }
    storeConstant(name, ConstValue{type, value}, nameIndex);
    return;
  }
  if (typeKind == semir::TypeKind::Integer) {
    llvm::APInt result = parseMetaIntExpr(cursor, 1024);
    unsigned bits = typeData0;
    if (!result.isSignedIntN(bits) && !result.isIntN(bits)) {
      llvm::SmallString<32> text;
      result.toString(text, 10, true);
      error(DiagnosticID::err_integer_range, nameIndex,
            {text.str().str(), std::to_string(bits)});
    }
    value = Module.Constants.addInteger(type, result.trunc(bits));
  } else if (typeKind == semir::TypeKind::Float) {
    value = parseConstant(type, cursor);
  } else if (typeKind == semir::TypeKind::TargetExt &&
             Module.Names.get(semir::NameId(typeData0)) == "str") {
    value = parseConstant(type, cursor);
  } else {
    value = parseConstant(type, cursor);
  }

  storeConstant(name, ConstValue{type, value}, nameIndex);
}

void Sema::Impl::evaluateFunctionConstants(const FunctionInfo &info) {
  if (!info.BodyOpen.isValid() || !info.BodyEnd.isValid())
    return;
  uint32_t begin = info.BodyOpen.getRawEncoding() + 1;
  uint32_t end = info.BodyEnd.getRawEncoding();
  for (uint32_t index = begin; index < end; ++index) {
    TokenIndex tokenIndex(index);
    TokenKind tokenKind = this->syntax().Tokens.getToken(tokenIndex).Kind;
    if (tokenKind == TokenKind::LBrace) {
      LocalConstScopes.push_back(ConstScope{});
      continue;
    }
    if (tokenKind == TokenKind::RBrace) {
      if (LocalConstScopes.size() > 1)
        LocalConstScopes.pop_back();
      continue;
    }
    bool lineStart = index == begin ||
                     this->syntax().Tokens.getLine(tokenIndex) >
                         this->syntax().Tokens.getLine(TokenIndex(index - 1));
    llvm::StringRef word = this->syntax().Tokens.getSpelling(tokenIndex);
    if (!lineStart || (word != "const" && word != "static_assert"))
      continue;
    uint32_t last = index;
    uint32_t line = this->syntax().Tokens.getLine(tokenIndex);
    unsigned depth = 0;
    for (uint32_t j = index; j < end; ++j) {
      TokenKind kind = this->syntax().Tokens.getToken(TokenIndex(j)).Kind;
      if (depth == 0 && j != index &&
          this->syntax().Tokens.getLine(TokenIndex(j)) > line)
        break;
      bool trackAngles = word == "const";
      if (kind == TokenKind::LParen || kind == TokenKind::LBracket ||
          kind == TokenKind::LBrace || (trackAngles && kind == TokenKind::Less))
        ++depth;
      else if (kind == TokenKind::RParen || kind == TokenKind::RBracket ||
               kind == TokenKind::RBrace ||
               (trackAngles && kind == TokenKind::Greater)) {
        if (depth != 0)
          --depth;
      }
      last = j;
    }
    NodeKind nodeKind = word == "static_assert" ? NodeKind::MetaStaticAssert
                                                : NodeKind::MetaConst;
    NodeId node = this->syntax().Tree.addNode(
        nodeKind, tokenIndex, TokenIndex(last),
        static_cast<uint32_t>(this->syntax().Tree.size()));
    if (word == "static_assert")
      parseStaticAssert(node);
    else
      parseConst(node);
    index = last;
  }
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
      if (negative) {
        if (value.isMinSignedValue()) {
          error(DiagnosticID::err_constant_limit, cursor.getIndex());
          return llvm::APInt(width, 0);
        }
        return -value;
      }
      if (complement)
        return ~value;
      return value;
    }
    if (cursor.at(TokenKind::MetaName)) {
      std::string name = stripSigil(cursor.spelling());
      TokenIndex location = cursor.getIndex();
      cursor.advance();
      auto constant = getConstValue(name);
      if (!constant) {
        error(DiagnosticID::err_unknown_symbol, location, {name});
        return llvm::APInt(width, 0);
      }
      if (!constant->isValid()) {
        error(DiagnosticID::err_unknown_symbol, location, {name});
        return llvm::APInt(width, 0);
      }
      if (Module.Constants.get(*constant).Kind !=
          semir::ConstantKind::Integer) {
        error(DiagnosticID::err_constant, location,
              {"constant is not an integer"});
        return llvm::APInt(width, 0);
      }
      return Module.Constants.getInteger(*constant).sextOrTrunc(width);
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
    else if (op == "<<" || op == ">>") {
      if (rhs.isNegative()) {
        error(DiagnosticID::err_negative_shift, cursor.getIndex());
        lhs = llvm::APInt(width, 0);
      } else if (rhs.getActiveBits() > 64 || rhs.getLimitedValue() >= width) {
        error(DiagnosticID::err_constant_limit, cursor.getIndex());
        lhs = llvm::APInt(width, 0);
      } else {
        unsigned count = static_cast<unsigned>(rhs.getLimitedValue());
        if (op == "<<") {
          bool overflow = false;
          lhs = lhs.sshl_ov(count, overflow);
          if (overflow) {
            error(DiagnosticID::err_constant_limit, cursor.getIndex());
            lhs = llvm::APInt(width, 0);
          }
        } else {
          lhs = lhs.ashr(count);
        }
      }
    } else if (op == "+") {
      bool overflow = false;
      lhs = lhs.sadd_ov(rhs, overflow);
      if (overflow) {
        error(DiagnosticID::err_constant_limit, cursor.getIndex());
        lhs = llvm::APInt(width, 0);
      }
    } else if (op == "-") {
      bool overflow = false;
      lhs = lhs.ssub_ov(rhs, overflow);
      if (overflow) {
        error(DiagnosticID::err_constant_limit, cursor.getIndex());
        lhs = llvm::APInt(width, 0);
      }
    } else if (op == "*") {
      bool overflow = false;
      lhs = lhs.smul_ov(rhs, overflow);
      if (overflow) {
        error(DiagnosticID::err_constant_limit, cursor.getIndex());
        lhs = llvm::APInt(width, 0);
      }
    } else if (op == "/") {
      if (rhs.isZero()) {
        error(DiagnosticID::err_division_by_zero, cursor.getIndex());
        lhs = llvm::APInt(width, 0);
      } else if (lhs.isMinSignedValue() && rhs.isAllOnes()) {
        error(DiagnosticID::err_constant_limit, cursor.getIndex());
        lhs = llvm::APInt(width, 0);
      } else {
        lhs = lhs.sdiv(rhs);
      }
    } else if (op == "%") {
      if (rhs.isZero()) {
        error(DiagnosticID::err_division_by_zero, cursor.getIndex());
        lhs = llvm::APInt(width, 0);
      } else if (lhs.isMinSignedValue() && rhs.isAllOnes()) {
        lhs = llvm::APInt(width, 0);
      } else {
        lhs = lhs.srem(rhs);
      }
    }
  }
  return lhs;
}

unsigned Sema::Impl::getPointerWidth() const {
  std::string triple = Options.TargetTriple;
  if (triple.empty())
    triple = llvm::sys::getDefaultTargetTriple();
  return llvm::Triple(triple).isArch64Bit() ? 64 : 32;
}

uint64_t Sema::Impl::getTypeAlign(semir::TypeId type) const {
  return semir::getTypeAlign(Module, type, getPointerWidth());
}

uint64_t Sema::Impl::getTypeSize(semir::TypeId type) const {
  return semir::getTypeSize(Module, type, getPointerWidth());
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

void Sema::Impl::reportStaticAssertFailure(NodeId node,
                                           llvm::StringRef message) {
  SourceLocation location =
      this->syntax().Tree.getLocation(this->syntax().Tokens, node);
  DiagnosticBuilder builder = Diagnostics.report(
      DiagnosticID::err_static_assert_failed, location, {message.str()});
  for (const auto &entry : InstantiationStack)
    builder.addNote(entry.first,
                    "instantiated here with arguments (" + entry.second + ")");
}

void Sema::Impl::parseStaticAssert(NodeId node) {
  Cursor cursor(this->syntax().Tokens, this->syntax().Tree.getTokenIndex(node),
                this->syntax().Tree.getEndTokenIndex(node));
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
      reportStaticAssertFailure(node, message);
    }
    return;
  }
  if (cursor.at(TokenKind::GlobalName) &&
      MetaFunctions.count(stripSigil(cursor.spelling()))) {
    std::string function = stripSigil(cursor.spelling());
    TokenIndex location = cursor.getIndex();
    cursor.advance();
    llvm::SmallVector<meta::Value, 4> arguments;
    if (!parseMetaArguments(cursor, arguments)) {
      error(DiagnosticID::err_meta_type, location,
            {"static assertion predicate arguments"});
      return;
    }
    auto value = evaluateMetaFunctionValue(function, arguments, location);
    if (!value) {
      error(DiagnosticID::err_meta_diagnostic, location,
            {llvm::toString(value.takeError())});
      return;
    }
    if (value->Kind != meta::ValueKind::Integer) {
      error(DiagnosticID::err_meta_type, location,
            {"boolean meta predicate result", function});
      return;
    }
    bool condition = !value->Integer.isZero();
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
      reportStaticAssertFailure(node, message);
    }
    return;
  }
  bool condition = true;
  // Configuration predicates are evaluated from their token spelling first.
  std::string conditionText;
  unsigned conditionDepth = 0;
  for (uint32_t i = begin; i <= end; ++i) {
    TokenKind kind = this->syntax().Tokens.getToken(TokenIndex(i)).Kind;
    if (kind == TokenKind::LParen)
      ++conditionDepth;
    else if (kind == TokenKind::RParen && conditionDepth != 0)
      --conditionDepth;
    else if (kind == TokenKind::Comma && conditionDepth == 0)
      break;
    if (!conditionText.empty())
      conditionText += ' ';
    conditionText += this->syntax().Tokens.getSpelling(TokenIndex(i)).str();
  }
  if (conditionText.find("cfg") != std::string::npos ||
      conditionText.find("target_") != std::string::npos ||
      conditionText.find("llvm_version") != std::string::npos ||
      conditionText.find("@pllvm.") != std::string::npos) {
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
        condition = lhs.slt(rhs);
      else if (op == "<=")
        condition = lhs.sle(rhs);
      else if (op == ">")
        condition = lhs.sgt(rhs);
      else
        condition = lhs.sge(rhs);
    } else {
      condition = !lhs.isZero();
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
    reportStaticAssertFailure(node, message);
  }
}

void Sema::Impl::parseTemplateDefinition(NodeId node) {
  Cursor cursor(this->syntax().Tokens, this->syntax().Tree.getTokenIndex(node),
                this->syntax().Tree.getEndTokenIndex(node));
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
  definition.File = ActiveFile ? ActiveFile : &Parsed;
  definition.DefiningModule = Options.ModulePath;
  if (FileFastMathSeen) {
    definition.HasFastMathDefaults = true;
    definition.FastMathFlags |= FileFastMathFlags;
  }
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
    for (; close <= this->syntax().Tree.getEndTokenIndex(node).getRawEncoding();
         ++close) {
      TokenKind kind = this->syntax().Tokens.getToken(TokenIndex(close)).Kind;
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
    error(DiagnosticID::err_template_parameter, cursor.getIndex(),
          {"a template requires a parameter list"});
    return;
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
      TokenKind kind = this->syntax().Tokens.getToken(TokenIndex(i)).Kind;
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
  llvm::StringSet<> parameterNames;
  for (auto span : spans) {
    Cursor paramCursor(this->syntax().Tokens, span.first, span.second);
    if (paramCursor.atEnd())
      continue;
    TemplateParam param;
    TokenIndex paramStart = paramCursor.getIndex();
    if (paramCursor.at(TokenKind::Identifier) &&
        isTypeKeyword(paramCursor.spelling())) {
      // Value parameter: <type> <name>.
      param.Type = parseType(paramCursor);
      const semir::Type &record = Module.Types.get(param.Type);
      if (record.Kind == semir::TypeKind::Integer ||
          record.Kind == semir::TypeKind::Byte)
        param.ParamKind = TemplateParam::Kind::Integer;
      else if (record.Kind == semir::TypeKind::Float)
        param.ParamKind = TemplateParam::Kind::Float;
      else if (record.Kind == semir::TypeKind::TargetExt &&
               Module.Names.get(semir::NameId(record.Data0)) == "str")
        param.ParamKind = TemplateParam::Kind::String;
      else {
        error(DiagnosticID::err_template_parameter, paramStart,
              {"value parameters must be integer, floating-point, or string"});
        continue;
      }
      if (!paramCursor.at(TokenKind::Identifier)) {
        error(DiagnosticID::err_template_parameter, paramStart,
              {"a value parameter requires a name"});
        continue;
      }
      param.Name = paramCursor.spelling().str();
      paramCursor.advance();
      if (!paramCursor.atEnd())
        error(DiagnosticID::err_template_parameter, paramCursor.getIndex(),
              {"unexpected token after value parameter name"});
    } else {
      if (!paramCursor.at(TokenKind::Identifier) &&
          !paramCursor.at(TokenKind::MetaName)) {
        error(DiagnosticID::err_template_parameter, paramStart,
              {"a type parameter requires a name"});
        continue;
      }
      param.Name = stripSigil(paramCursor.spelling());
      paramCursor.advance();
      if (param.Name.empty()) {
        error(DiagnosticID::err_template_parameter, paramStart,
              {"a type parameter requires a name"});
        continue;
      }
      if (paramCursor.consume(TokenKind::Colon)) {
        if (!paramCursor.at(TokenKind::Identifier)) {
          error(DiagnosticID::err_template_parameter, paramCursor.getIndex(),
                {"expected a constraint name"});
          continue;
        }
        TokenIndex constraintIndex = paramCursor.getIndex();
        param.Constraint = paramCursor.spelling().str();
        paramCursor.advance();
        if (!isKnownTemplateConstraint(param.Constraint)) {
          error(DiagnosticID::err_template_constraint_unknown, constraintIndex,
                {param.Constraint});
          param.Constraint.clear();
        }
        if (!paramCursor.atEnd())
          error(DiagnosticID::err_template_parameter, paramCursor.getIndex(),
                {"unexpected token after constraint"});
      } else if (!paramCursor.atEnd()) {
        error(DiagnosticID::err_template_parameter, paramCursor.getIndex(),
              {"unexpected token after type parameter name"});
      }
      param.ParamKind = TemplateParam::Kind::Type;
    }
    if (!parameterNames.insert(param.Name).second) {
      error(DiagnosticID::err_template_parameter, paramStart,
            {"duplicate parameter name '" + param.Name + "'"});
      continue;
    }
    definition.Params.push_back(std::move(param));
  }

  // Skip to the function parameter list, then find the body braces.
  while (!cursor.atEnd() && !cursor.at(TokenKind::LParen))
    cursor.advance();
  if (cursor.at(TokenKind::LParen)) {
    unsigned depth = 0;
    for (uint32_t i = cursor.getIndex().getRawEncoding();
         i <= this->syntax().Tree.getEndTokenIndex(node).getRawEncoding();
         ++i) {
      TokenKind kind = this->syntax().Tokens.getToken(TokenIndex(i)).Kind;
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
  definition.BodyClose = this->syntax().Tree.getEndTokenIndex(node);
  if (Templates.count(definition.Name)) {
    error(DiagnosticID::err_duplicate_definition, nameIndex, {definition.Name});
    return;
  }
  Templates[definition.Name] = std::move(definition);
}

void Sema::Impl::prepareTemplates() {
  for (NodeId item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(item) != NodeKind::MetaTemplate)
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
  case semir::TypeKind::Byte:
    return "y" + std::to_string(record.Data0);
  case semir::TypeKind::X86AMX:
    return "z";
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
    return "p" + std::to_string(record.Data1);
  case semir::TypeKind::Array:
    return "a" + std::to_string(record.Data1) + "_" +
           typeMangling(semir::TypeId(record.Data0));
  case semir::TypeKind::Vector:
    return (record.Flags & 1 ? "W" : "w") + std::to_string(record.Data1) + "_" +
           typeMangling(semir::TypeId(record.Data0));
  case semir::TypeKind::Struct: {
    if (semir::NameId(record.Data2).isValid()) {
      llvm::StringRef name = Module.Names.get(semir::NameId(record.Data2));
      semir::NameId moduleId = Module.Types.getStructModule(type);
      llvm::StringRef module = moduleId.isValid()
                                   ? Module.Names.get(moduleId)
                                   : llvm::StringRef(Options.ModulePath);
      std::string result = "s" + std::to_string(module.size()) + "_" +
                           module.str() + "_" + std::to_string(name.size()) +
                           "_" + name.str();
      if ((record.Flags & 2) == 0) {
        result += (record.Flags & 1) != 0 ? "_P" : "_S";
        result += std::to_string(record.Data1) + "_";
        for (semir::TypeId field :
             Module.Types.getTypeList(record.Data0, record.Data1)) {
          result += typeMangling(field);
          result += "_";
        }
      }
      return result;
    }
    std::string result = "t";
    result += (record.Flags & 1) != 0 ? "P" : "S";
    result += std::to_string(record.Data1) + "_";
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
    std::string result = "e" + std::to_string(name.size()) + "_" + name.str();
    result += "_" + std::to_string(record.Data2);
    for (semir::TypeId parameter :
         Module.Types.getTypeList(record.Data1, record.Data2)) {
      result += "_";
      result += typeMangling(parameter);
    }
    llvm::ArrayRef<uint32_t> integers = Module.Types.getTargetExtIntegers(type);
    result += "_" + std::to_string(integers.size());
    for (uint32_t value : integers)
      result += "_" + std::to_string(value);
    return result;
  }
  }
  return "v";
}

static std::string hexBytes(llvm::StringRef bytes) {
  static const char Digits[] = "0123456789abcdef";
  std::string result;
  result.reserve(bytes.size() * 2);
  for (unsigned char byte : bytes) {
    result.push_back(Digits[byte >> 4]);
    result.push_back(Digits[byte & 0xf]);
  }
  return result;
}

std::string
Sema::Impl::templateMangling(const TemplateDef &definition,
                             llvm::ArrayRef<semir::TypeId> typeArgs,
                             llvm::ArrayRef<semir::ConstantId> valueArgs) {
  std::string module = definition.DefiningModule;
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
        llvm::APInt value = Module.Constants.getInteger(valueArgs[valueIndex]);
        bool negative = value.isNegative();
        if (negative)
          value = -value;
        llvm::SmallString<32> text;
        value.toString(text, 10, false);
        result += "C";
        result += std::to_string(Module.Types.get(constant.Type).Data0);
        result += "_";
        if (negative)
          result += "n";
        result += text.str().str();
        result += "_";
      } else if (constant.Kind == semir::ConstantKind::Float) {
        const llvm::APFloat &value =
            Module.Constants.getFloat(valueArgs[valueIndex]);
        unsigned width = value.bitcastToAPInt().getBitWidth();
        llvm::SmallString<40> bits;
        value.bitcastToAPInt().toString(bits, 16, false, false, false);
        unsigned digits = (width + 3) / 4;
        std::string padded(digits > bits.size() ? digits - bits.size() : 0,
                           '0');
        padded += bits.str().str();
        result += "F";
        result += std::to_string(width);
        result += "_";
        result += padded;
        result += "_";
      } else if (constant.Kind == semir::ConstantKind::String) {
        llvm::StringRef bytes =
            Module.Constants.getString(valueArgs[valueIndex]);
        result += "S";
        result += std::to_string(bytes.size());
        result += "_";
        result += hexBytes(bytes);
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
  const ParsedFile &callerFile = ActiveFile ? *ActiveFile : Parsed;
  SourceLocation useSourceLocation;
  if (useLocation.isValid())
    useSourceLocation = callerFile.Tokens.getLocation(useLocation);
  if (InstantiationDepth >= Options.TemplateInstantiationDepth) {
    error(DiagnosticID::err_template_recursion_limit, useLocation,
          {std::to_string(Options.TemplateInstantiationDepth)});
    return {};
  }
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
    if (param.Constraint.empty() || param.Constraint == "any")
      matches = true;
    else if (param.Constraint == "integer")
      matches = record.Kind == semir::TypeKind::Integer ||
                record.Kind == semir::TypeKind::Byte;
    else if (param.Constraint == "float")
      matches = record.Kind == semir::TypeKind::Float;
    else if (param.Constraint == "ptr")
      matches = record.Kind == semir::TypeKind::Pointer;
    else if (param.Constraint == "numeric")
      matches = record.Kind == semir::TypeKind::Integer ||
                record.Kind == semir::TypeKind::Byte ||
                record.Kind == semir::TypeKind::Float;
    else if (param.Constraint == "scalar")
      matches = record.Kind == semir::TypeKind::Integer ||
                record.Kind == semir::TypeKind::Byte ||
                record.Kind == semir::TypeKind::Float ||
                record.Kind == semir::TypeKind::Pointer;
    else if (param.Constraint == "vector") {
      if (record.Kind == semir::TypeKind::Vector) {
        semir::TypeKind element =
            Module.Types.get(semir::TypeId(record.Data0)).Kind;
        matches = element == semir::TypeKind::Integer ||
                  element == semir::TypeKind::Byte ||
                  element == semir::TypeKind::Float ||
                  element == semir::TypeKind::Pointer;
      } else {
        matches = false;
      }
    } else if (param.Constraint == "aggregate")
      matches = record.Kind == semir::TypeKind::Array ||
                record.Kind == semir::TypeKind::Struct;
    else if (param.Constraint == "sized")
      matches =
          record.Kind != semir::TypeKind::Void &&
          record.Kind != semir::TypeKind::Label &&
          record.Kind != semir::TypeKind::Token &&
          record.Kind != semir::TypeKind::Metadata &&
          record.Kind != semir::TypeKind::Function &&
          !(record.Kind == semir::TypeKind::Struct && (record.Flags & 2) != 0);
    else {
      error(DiagnosticID::err_template_constraint_unknown, useLocation,
            {param.Constraint});
      return {};
    }
    if (!matches) {
      error(DiagnosticID::err_template_constraint, useLocation,
            {typeMangling(argument), param.Constraint});
      return {};
    }
  }

  llvm::SmallVector<semir::ConstantId, 0> canonicalValues;
  size_t valueCheckIndex = 0;
  for (const TemplateParam &param : definition.Params) {
    if (param.ParamKind == TemplateParam::Kind::Type)
      continue;
    semir::ConstantId id = valueArgs[valueCheckIndex++];
    const semir::Constant &constant = Module.Constants.get(id);
    bool typeMatches = sameType(constant.Type, param.Type);
    if (!typeMatches) {
      const semir::Type &actual = Module.Types.get(constant.Type);
      const semir::Type &expected = Module.Types.get(param.Type);
      typeMatches = actual.Kind == semir::TypeKind::TargetExt &&
                    expected.Kind == semir::TypeKind::TargetExt &&
                    Module.Names.get(semir::NameId(actual.Data0)) == "str" &&
                    Module.Names.get(semir::NameId(expected.Data0)) == "str";
    }
    bool kindMatches = false;
    switch (param.ParamKind) {
    case TemplateParam::Kind::Integer:
      kindMatches = constant.Kind == semir::ConstantKind::Integer;
      break;
    case TemplateParam::Kind::Float:
      kindMatches = constant.Kind == semir::ConstantKind::Float;
      break;
    case TemplateParam::Kind::String:
      kindMatches = constant.Kind == semir::ConstantKind::String;
      break;
    case TemplateParam::Kind::Type:
      break;
    }
    if (!typeMatches || !kindMatches) {
      error(DiagnosticID::err_constant_type, useLocation, {param.Name});
      return {};
    }
    canonicalValues.push_back(id);
  }

  std::string key = templateMangling(definition, typeArgs, canonicalValues);
  auto cached = InstantiationCache.find(key);
  if (cached != InstantiationCache.end())
    return cached->second;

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
      ConstBindings[param.Name] = canonicalValues[valueIndex++];
    }
  }
  ++InstantiationDepth;

  ParsedFile *savedFile = ActiveFile;
  ActiveFile = definition.File;
  auto parseTemplateAttributes =
      [&](Cursor &cursor,
          llvm::SmallVectorImpl<semir::AttributeId> &attributes) {
        while (!cursor.atEnd()) {
          if (cursor.at(TokenKind::AttrGroup)) {
            unsigned group = 0;
            llvm::StringRef number = cursor.spelling().drop_front();
            if (!number.getAsInteger(10, group)) {
              auto found = AttributeGroups.find(group);
              if (found != AttributeGroups.end())
                attributes.append(found->second.begin(), found->second.end());
            }
            cursor.advance();
            continue;
          }
          if (!cursor.at(TokenKind::Identifier) ||
              !isAttributeKeyword(cursor.spelling()) ||
              isTypeKeyword(cursor.spelling()))
            break;
          semir::AttributeId attribute = parseSingleAttribute(cursor);
          if (!attribute.isValid())
            break;
          attributes.push_back(attribute);
        }
      };

  // Parse the return type and parameter list with substitutions active.
  Cursor returnCursor(this->syntax().Tokens, definition.ReturnBegin,
                      definition.ReturnEnd);
  llvm::SmallVector<semir::AttributeId, 0> returnAttributes;
  parseTemplateAttributes(returnCursor, returnAttributes);
  semir::TypeId returnType = parseType(returnCursor);
  llvm::SmallVector<semir::TypeId, 0> paramTypes;
  llvm::SmallVector<std::string, 0> paramNames;
  llvm::SmallVector<llvm::SmallVector<semir::AttributeId, 0>, 0>
      paramAttributes;
  bool varArg = false;

  Cursor header(this->syntax().Tokens, definition.ReturnEnd,
                definition.BodyOpen);
  while (!header.atEnd() && !header.at(TokenKind::LParen))
    header.advance();
  if (header.consume(TokenKind::LParen)) {
    while (!header.atEnd() && !header.at(TokenKind::RParen)) {
      if (header.at(TokenKind::Ellipsis)) {
        varArg = true;
        header.advance();
        break;
      }
      llvm::SmallVector<semir::AttributeId, 0> attributes;
      parseTemplateAttributes(header, attributes);
      semir::TypeId paramType = parseType(header);
      parseTemplateAttributes(header, attributes);
      std::string paramName;
      if (header.at(TokenKind::LocalName)) {
        paramName = stripSigil(header.spelling());
        header.advance();
      }
      parseTemplateAttributes(header, attributes);
      paramTypes.push_back(paramType);
      paramNames.push_back(std::move(paramName));
      paramAttributes.push_back(std::move(attributes));
      if (!header.consume(TokenKind::Comma))
        break;
    }
  }

  std::string mangled = key;
  semir::NameId nameId = Module.Names.add(mangled);
  semir::TypeId functionType =
      Module.Types.addFunction(returnType, paramTypes, varArg);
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
  stored.ReturnAttributes = std::move(returnAttributes);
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
    stored.ParamAttributes.push_back(std::move(paramAttributes[i]));
  }
  TokenIndex definitionToken =
      this->syntax().Tree.getTokenIndex(definition.Node);
  validateTargetAttributeTargets(stored.ReturnAttributes, definitionToken);
  validateTargetAttributeTargets(stored.Attributes, definitionToken);
  for (const auto &attributes : stored.ParamAttributes)
    validateTargetAttributeTargets(attributes, definitionToken);
  applyDefaultAttributes(stored);
  getCImporter().addTargetExtensionAttributes(stored);
  validateTargetSettings(definition.Node, stored);

  llvm::StringMap<semir::ValueId> savedValues;
  savedValues.swap(NamedValues);
  llvm::StringMap<semir::BlockId> savedBlocks;
  savedBlocks.swap(NamedBlocks);
  llvm::StringMap<ConstValue> savedConsts = ConstValues;
  const semir::Module *savedTemplateModule = ActiveTemplateModule;
  TokenIndex savedInstantiationLocation = ActiveInstantiationLocation;
  std::string savedInstantiationArguments =
      std::move(ActiveInstantiationArguments);
  llvm::StringMap<semir::MetadataId> savedMetadataDefs;
  bool useTemplateMetadata = !definition.MetadataDefs.empty();
  if (useTemplateMetadata) {
    savedMetadataDefs.swap(MetadataDefs);
    MetadataDefs = definition.MetadataDefs;
  }
  ActiveTemplateModule = definition.SourceModule;
  ActiveInstantiationLocation = useLocation;
  {
    std::string arguments;
    for (semir::TypeId argument : typeArgs) {
      if (!arguments.empty())
        arguments += ", ";
      arguments += typeMangling(argument);
    }
    for (semir::ConstantId argument : valueArgs) {
      if (!arguments.empty())
        arguments += ", ";
      const semir::Constant &constant = Module.Constants.get(argument);
      if (constant.Kind == semir::ConstantKind::Integer) {
        llvm::SmallString<32> text;
        Module.Constants.getInteger(argument).toString(text, 10, true);
        arguments += text.str();
      } else if (constant.Kind == semir::ConstantKind::Float) {
        llvm::SmallString<32> text;
        Module.Constants.getFloat(argument).bitcastToAPInt().toString(text, 16,
                                                                      false);
        arguments += text.str();
      } else if (constant.Kind == semir::ConstantKind::String) {
        arguments += Module.Constants.getString(argument).str();
      }
    }
    ActiveInstantiationArguments = std::move(arguments);
    InstantiationStack.push_back(
        {useSourceLocation, ActiveInstantiationArguments});
  }
  parseTemplateBody(definition, functionId, paramNames);
  ActiveTemplateModule = savedTemplateModule;
  if (useTemplateMetadata)
    MetadataDefs.swap(savedMetadataDefs);
  if (!InstantiationStack.empty())
    InstantiationStack.pop_back();
  ActiveInstantiationLocation = savedInstantiationLocation;
  ActiveInstantiationArguments = std::move(savedInstantiationArguments);
  ConstValues = std::move(savedConsts);
  NamedValues.swap(savedValues);
  NamedBlocks.swap(savedBlocks);

  ActiveFile = savedFile;
  --InstantiationDepth;
  TypeBindings.swap(savedTypes);
  ConstBindings.swap(savedConstants);
  return functionId;
}

void Sema::Impl::parseTemplateBody(const TemplateDef &definition,
                                   semir::FunctionId functionId,
                                   llvm::ArrayRef<std::string> paramNames) {
  const ParsedFile &file = definition.File ? *definition.File : Parsed;
  ParsedFile *savedFile = ActiveFile;
  ActiveFile = definition.File ? definition.File : &Parsed;

  TokenIndex bodyBegin(definition.BodyOpen.getRawEncoding() + 1);
  uint32_t begin = bodyBegin.getRawEncoding();
  uint32_t end = definition.BodyClose.getRawEncoding();

  // Compile-time statements are evaluated in source order and removed from
  // the instruction stream. Everything else is parsed by the normal function
  // body parser.
  llvm::SmallVector<Token, 0> bodyTokens;
  llvm::DenseMap<uint32_t, std::string> bodySpellings;
  llvm::DenseMap<uint32_t, uint32_t> bodyLines;
  auto appendBodyToken = [&](uint32_t index) {
    uint32_t position = static_cast<uint32_t>(bodyTokens.size());
    bodyTokens.push_back(file.Tokens.getToken(TokenIndex(index)));
    bodySpellings[position] = file.Tokens.getSpelling(TokenIndex(index)).str();
    bodyLines[position] = file.Tokens.getLine(TokenIndex(index));
  };

  uint32_t index = begin;
  while (index < end) {
    bool lineStart =
        index == begin || file.Tokens.getLine(TokenIndex(index)) >
                              file.Tokens.getLine(TokenIndex(index - 1));
    llvm::StringRef word = file.Tokens.getSpelling(TokenIndex(index));
    if (lineStart && (word == "static_assert" || word == "const")) {
      uint32_t last = index;
      uint32_t line = file.Tokens.getLine(TokenIndex(index));
      unsigned depth = 0;
      for (uint32_t j = index; j < end; ++j) {
        TokenKind tokenKind = file.Tokens.getToken(TokenIndex(j)).Kind;
        if (depth == 0 && j != index &&
            file.Tokens.getLine(TokenIndex(j)) > line)
          break;
        if (tokenKind == TokenKind::LParen ||
            tokenKind == TokenKind::LBracket ||
            tokenKind == TokenKind::LBrace || tokenKind == TokenKind::Less)
          ++depth;
        else if (tokenKind == TokenKind::RParen ||
                 tokenKind == TokenKind::RBracket ||
                 tokenKind == TokenKind::RBrace ||
                 tokenKind == TokenKind::Greater) {
          if (depth != 0)
            --depth;
        }
        last = j;
      }
      NodeKind nodeKind = word == "static_assert" ? NodeKind::MetaStaticAssert
                                                  : NodeKind::MetaConst;
      NodeId node = this->syntax().Tree.addNode(
          nodeKind, TokenIndex(index), TokenIndex(last),
          static_cast<uint32_t>(this->syntax().Tree.size()));
      if (word == "static_assert")
        parseStaticAssert(node);
      else
        parseConst(node);
      index = last + 1;
      continue;
    }
    appendBodyToken(index);
    ++index;
  }

  // Detect whether the body already begins with a label. Attributes before a
  // label are skipped.
  bool startsWithLabel = false;
  size_t probe = 0;
  while (probe < bodyTokens.size()) {
    if (bodyTokens[probe].Kind == TokenKind::Hash) {
      unsigned depth = 0;
      ++probe;
      while (probe < bodyTokens.size()) {
        TokenKind tokenKind = bodyTokens[probe].Kind;
        if (tokenKind == TokenKind::LBracket)
          ++depth;
        else if (tokenKind == TokenKind::RBracket) {
          --depth;
          if (depth == 0) {
            ++probe;
            break;
          }
        }
        ++probe;
      }
      continue;
    }
    if ((bodyTokens[probe].Kind == TokenKind::Identifier ||
         bodyTokens[probe].Kind == TokenKind::String ||
         bodyTokens[probe].Kind == TokenKind::Integer) &&
        probe + 1 < bodyTokens.size() &&
        bodyTokens[probe + 1].Kind == TokenKind::Colon)
      startsWithLabel = true;
    break;
  }

  llvm::SmallVector<Token, 0> wrapperTokens;
  llvm::DenseMap<uint32_t, std::string> wrapperSpellings;
  llvm::DenseMap<uint32_t, uint32_t> wrapperLines;
  uint32_t syntheticOffset = bodyTokens.empty() ? 0 : bodyTokens.front().Offset;
  uint32_t syntheticLine = bodyTokens.empty()
                               ? file.Tokens.getLine(TokenIndex(begin))
                               : bodyLines.lookup(0);
  auto addSynthetic = [&](llvm::StringRef text, TokenKind kind) {
    uint32_t position = static_cast<uint32_t>(wrapperTokens.size());
    wrapperTokens.push_back(
        Token{kind, syntheticOffset, static_cast<uint32_t>(text.size())});
    wrapperSpellings[position] = text.str();
    wrapperLines[position] = syntheticLine;
  };
  addSynthetic("define", TokenKind::Identifier);
  addSynthetic("void", TokenKind::Identifier);
  addSynthetic("@__pllvm_template_body", TokenKind::GlobalName);
  addSynthetic("(", TokenKind::LParen);
  addSynthetic(")", TokenKind::RParen);
  addSynthetic("{", TokenKind::LBrace);
  if (!startsWithLabel) {
    addSynthetic("entry", TokenKind::Identifier);
    addSynthetic(":", TokenKind::Colon);
  }
  for (size_t i = 0; i != bodyTokens.size(); ++i) {
    uint32_t position = static_cast<uint32_t>(wrapperTokens.size());
    wrapperTokens.push_back(bodyTokens[i]);
    wrapperSpellings[position] = bodySpellings.lookup(i);
    wrapperLines[position] = bodyLines.lookup(i);
  }
  addSynthetic("}", TokenKind::RBrace);
  wrapperTokens.push_back(
      Token{TokenKind::Eof,
            static_cast<uint32_t>(
                SourceManagerRef.getBuffer(file.getFileID()).size()),
            0});
  wrapperSpellings[static_cast<uint32_t>(wrapperTokens.size() - 1)] = "";

  TokenizedBuffer wrapper(SourceManagerRef, file.getFileID(),
                          std::move(wrapperTokens), std::move(wrapperSpellings),
                          std::move(wrapperLines));
  ParsedFile parsed =
      Parser::parseTokens(SourceManagerRef, std::move(wrapper), Diagnostics);
  if (Diagnostics.hasErrors()) {
    ActiveFile = savedFile;
    return;
  }
  NodeId functionNode;
  for (NodeId item : parsed.Items)
    if (parsed.Tree.getNodeKind(item) == NodeKind::FunctionDefinition) {
      functionNode = item;
      break;
    }
  if (!functionNode.isValid()) {
    error(DiagnosticID::err_expected_token, definition.Node,
          {"function body", "template body"});
    ActiveFile = savedFile;
    return;
  }

  auto wrapperFile = std::make_unique<ParsedFile>(std::move(parsed));
  ActiveFile = wrapperFile.get();
  FunctionInfo info;
  info.ID = functionId;
  info.Node = functionNode;
  info.BodyOpen = wrapperFile->Tree.getTokenIndex(functionNode);
  info.BodyEnd = wrapperFile->Tree.getEndTokenIndex(functionNode);
  info.HasBody = true;
  info.ParamNames.append(paramNames.begin(), paramNames.end());
  parseFunctionBody(info);
  ActiveFile = savedFile;
}

void Sema::Impl::parseProcMacroDefinition(NodeId node) {
  Cursor cursor(this->syntax().Tokens, this->syntax().Tree.getTokenIndex(node),
                this->syntax().Tree.getEndTokenIndex(node));
  if (!cursor.consumeKeyword("proc_macro") || !cursor.consumeKeyword("define"))
    return;
  while (!cursor.atEnd() && !cursor.at(TokenKind::GlobalName))
    cursor.advance();
  if (!cursor.at(TokenKind::GlobalName))
    return;
  ProcMacroDef definition;
  definition.Name = stripSigil(cursor.spelling());
  definition.Begin = this->syntax().Tree.getTokenIndex(node);
  definition.End = this->syntax().Tree.getEndTokenIndex(node);
  TokenIndex nameIndex = cursor.getIndex();
  if (llvm::StringRef(definition.Name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, nameIndex, {definition.Name});
  definition.Tokens = &this->syntax().Tokens;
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
  definition.BodyClose = this->syntax().Tree.getEndTokenIndex(node);
  auto existing = ProcMacros.find(definition.Name);
  if (existing != ProcMacros.end() &&
      existing->second.Tokens == &this->syntax().Tokens) {
    error(DiagnosticID::err_duplicate_definition, nameIndex, {definition.Name});
    return;
  }
  ProcMacros[definition.Name] = std::move(definition);
}

void Sema::Impl::prepareProcMacros() {
  for (NodeId item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(item) != NodeKind::MetaProcMacro)
      continue;
    if (!isEnabled(item))
      continue;
    parseProcMacroDefinition(item);
  }
}

Sema::Impl::ProcValue Sema::Impl::emitProcInstruction(
    semir::BlockId block, semir::Opcode kind, semir::TypeId type,
    llvm::ArrayRef<semir::ValueId> operands, TokenIndex location,
    uint16_t flags, uint32_t alignment, uint16_t predicate, uint32_t extra0,
    uint32_t extra1, uint32_t extra2, uint8_t tail, uint16_t callingConv,
    uint16_t fastMath, llvm::StringRef name) {
  InstructionEmission emission;
  emission.Kind = kind;
  emission.Type = type;
  emission.Block = block;
  emission.Location =
      ActiveProcInvocation.isValid() ? ActiveProcInvocation : location;
  emission.OpcodeToken = location;
  emission.ResultName = name.str();
  emission.Operands.append(operands.begin(), operands.end());
  emission.Flags = flags;
  emission.Alignment = alignment;
  emission.Predicate = predicate;
  emission.Extra0 = extra0;
  emission.Extra1 = extra1;
  emission.Extra2 = extra2;
  emission.TailCallKind = tail;
  emission.CallingConv = callingConv;
  emission.FastMathFlags = fastMath;
  semir::ValueId value = emitInstruction(emission);
  if (!value.isValid()) {
    ProcValue result;
    return result;
  }
  ProcValue result;
  result.ValueKind = ProcValue::Kind::Value;
  result.ID = value.getRawEncoding();
  return result;
}

Sema::Impl::ProcValue Sema::Impl::toHandle(semir::TypeId type) {
  ProcValue value;
  value.ValueKind = ProcValue::Kind::Type;
  value.ID = type.getRawEncoding();
  return value;
}

meta::Value Sema::Impl::procSpanValue(meta::ValueKind kind, uint64_t handle,
                                      TokenIndex begin, TokenIndex end) {
  meta::Value value = meta::Value::handle(kind, handle);
  auto fragment = std::make_shared<meta::CodeFragment>();
  std::string text;
  if (begin.isValid() && end.isValid() &&
      begin.getRawEncoding() <= end.getRawEncoding()) {
    for (uint32_t i = begin.getRawEncoding(); i <= end.getRawEncoding(); ++i) {
      meta::CodeFragment::Piece piece;
      piece.Tok = this->syntax().Tokens.getToken(TokenIndex(i));
      piece.Spelling = this->syntax().Tokens.getSpelling(TokenIndex(i)).str();
      piece.Line = this->syntax().Tokens.getLine(TokenIndex(i));
      if (!text.empty())
        text += " ";
      text += piece.Spelling;
      fragment->Pieces.push_back(std::move(piece));
    }
  }
  value.Text = std::move(text);
  value.Fragment = std::move(fragment);
  return value;
}

meta::Value Sema::Impl::toMetaValue(const ProcValue &value) const {
  switch (value.ValueKind) {
  case ProcValue::Kind::Invalid:
    return meta::Value();
  case ProcValue::Kind::Module:
    return meta::Value::handle(meta::ValueKind::Module, value.ID);
  case ProcValue::Kind::Function:
    return meta::Value::handle(meta::ValueKind::Function, value.ID);
  case ProcValue::Kind::Global:
    return meta::Value::handle(meta::ValueKind::Global, value.ID);
  case ProcValue::Kind::Metadata:
    return meta::Value::handle(meta::ValueKind::Metadata, value.ID);
  case ProcValue::Kind::DebugMetadata:
    return meta::Value::handle(meta::ValueKind::DebugMetadata, value.ID);
  case ProcValue::Kind::Block:
    return meta::Value::handle(meta::ValueKind::Block, value.ID);
  case ProcValue::Kind::Value:
    return meta::Value::handle(meta::ValueKind::Value, value.ID);
  case ProcValue::Kind::Attribute:
    return meta::Value::handle(meta::ValueKind::Attribute, value.ID);
  case ProcValue::Kind::Alias:
    return meta::Value::handle(meta::ValueKind::Alias, value.ID);
  case ProcValue::Kind::Type: {
    meta::Value result = meta::Value::handle(meta::ValueKind::Type, value.ID);
    result.Text = value.Text;
    return result;
  }
  case ProcValue::Kind::Symbol:
    return meta::Value::text(meta::ValueKind::Symbol, value.Text);
  case ProcValue::Kind::String:
    return meta::Value::text(meta::ValueKind::String, value.Text);
  case ProcValue::Kind::Integer:
    return meta::Value::integer(value.Integer);
  case ProcValue::Kind::Float:
    return meta::Value::floating(value.Float);
  case ProcValue::Kind::Code:
    return meta::Value::code(value.Fragment);
  case ProcValue::Kind::List: {
    std::vector<meta::Value> elements;
    for (uint64_t id : value.Elements)
      elements.push_back(meta::Value::handle(meta::ValueKind::Type, id));
    return meta::Value::list(std::move(elements));
  }
  }
  return meta::Value();
}

Sema::Impl::ProcValue
Sema::Impl::fromMetaValue(const meta::Value &value) const {
  ProcValue result;
  switch (value.Kind) {
  case meta::ValueKind::Void:
    break;
  case meta::ValueKind::Integer:
    result.ValueKind = ProcValue::Kind::Integer;
    result.Integer = value.Integer;
    break;
  case meta::ValueKind::Float:
    result.ValueKind = ProcValue::Kind::Float;
    result.Float = value.Float;
    break;
  case meta::ValueKind::String:
    result.ValueKind = ProcValue::Kind::String;
    result.Text = unquote(value.Text);
    break;
  case meta::ValueKind::Symbol:
    result.ValueKind = ProcValue::Kind::Symbol;
    result.Text = value.Text;
    if (!result.Text.empty() && result.Text.front() == '@')
      result.Text.erase(result.Text.begin());
    break;
  case meta::ValueKind::Type:
    result.ValueKind = ProcValue::Kind::Type;
    result.ID = value.Handle;
    result.Text = value.Text;
    break;
  case meta::ValueKind::Module:
    result.ValueKind = ProcValue::Kind::Module;
    result.ID = value.Handle;
    break;
  case meta::ValueKind::Function:
    result.ValueKind = ProcValue::Kind::Function;
    result.ID = value.Handle;
    break;
  case meta::ValueKind::Global:
    result.ValueKind = ProcValue::Kind::Global;
    result.ID = value.Handle;
    break;
  case meta::ValueKind::Block:
    result.ValueKind = ProcValue::Kind::Block;
    result.ID = value.Handle;
    break;
  case meta::ValueKind::Value:
    result.ValueKind = ProcValue::Kind::Value;
    result.ID = value.Handle;
    break;
  case meta::ValueKind::Attribute:
    result.ValueKind = ProcValue::Kind::Attribute;
    result.ID = value.Handle;
    break;
  case meta::ValueKind::Alias:
    result.ValueKind = ProcValue::Kind::Alias;
    result.ID = value.Handle;
    break;
  case meta::ValueKind::Metadata:
    result.ValueKind = ProcValue::Kind::Metadata;
    result.ID = value.Handle;
    break;
  case meta::ValueKind::DebugMetadata:
    result.ValueKind = ProcValue::Kind::DebugMetadata;
    result.ID = value.Handle;
    break;
  case meta::ValueKind::Code:
    result.ValueKind = ProcValue::Kind::Code;
    result.Fragment = value.Fragment;
    break;
  case meta::ValueKind::Aggregate:
  case meta::ValueKind::List:
    result.ValueKind = ProcValue::Kind::List;
    for (const meta::Value &element : value.Elements) {
      if (element.isHandle() || element.Kind == meta::ValueKind::Type)
        result.Elements.push_back(element.Handle);
      else if (element.Kind == meta::ValueKind::Integer)
        result.Elements.push_back(element.Integer.getZExtValue());
      else
        result.Elements.push_back(0);
    }
    break;
  case meta::ValueKind::Null:
    result.ValueKind = ProcValue::Kind::Integer;
    result.Integer = llvm::APInt(64, 0);
    break;
  }
  return result;
}

llvm::Expected<meta::Value>
Sema::Impl::resolveTypeValue(llvm::StringRef spelling, TokenIndex location) {
  (void)location;
  FileID file = SourceManagerRef.addBuffer("<meta-type>", spelling);
  TokenizedBuffer tokens = Lexer::tokenize(SourceManagerRef, file, Diagnostics);
  if (tokens.size() < 2)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "empty type spelling");
  Cursor cursor(tokens, TokenIndex(0), TokenIndex(tokens.size() - 2));
  semir::TypeId type = parseType(cursor);
  if (!type.isValid())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "invalid type spelling '" + spelling.str() +
                                       "'");
  return procSpanValue(meta::ValueKind::Type, type.getRawEncoding(),
                       TokenIndex(0), TokenIndex(tokens.size() - 2));
}

llvm::Expected<meta::Value>
Sema::Impl::findMetaConstantValue(llvm::StringRef name) {
  const ConstValue *binding = findLocalConst(name);
  if (!binding) {
    auto found = ConstValues.find(name);
    if (found != ConstValues.end())
      binding = &found->second;
  }
  if (!binding)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "unknown meta constant '$" + name.str() +
                                       "'");
  std::function<llvm::Expected<meta::Value>(semir::ConstantId)> convert =
      [&](semir::ConstantId id) -> llvm::Expected<meta::Value> {
    const semir::Constant &constant = Module.Constants.get(id);
    switch (constant.Kind) {
    case semir::ConstantKind::Integer:
      return meta::Value::integer(Module.Constants.getInteger(id));
    case semir::ConstantKind::Float:
      return meta::Value::floating(Module.Constants.getFloat(id));
    case semir::ConstantKind::String:
      return meta::Value::text(meta::ValueKind::String,
                               Module.Constants.getString(id).str());
    case semir::ConstantKind::List: {
      std::vector<meta::Value> elements;
      for (semir::ConstantId element : Module.Constants.getElements(id)) {
        auto value = convert(element);
        if (!value)
          return value.takeError();
        elements.push_back(std::move(*value));
      }
      return meta::Value::list(std::move(elements));
    }
    default:
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "constant has no compile-time value");
    }
  };
  auto value = convert(binding->Value);
  if (!value)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta constant '$" + name.str() +
                                       "' has no compile-time value: " +
                                       llvm::toString(value.takeError()));
  return *value;
}

namespace {
struct MetaValueKey {
  static void append(std::string &key, const meta::Value &value) {
    switch (value.Kind) {
    case meta::ValueKind::Integer: {
      llvm::SmallString<40> text;
      value.Integer.toString(text, 10, true);
      key += "i" + std::to_string(value.Integer.getBitWidth()) + ":" +
             text.str().str();
      break;
    }
    case meta::ValueKind::Float: {
      llvm::SmallString<40> text;
      value.Float.bitcastToAPInt().toString(text, 16, false);
      key += "f" + text.str().str();
      break;
    }
    case meta::ValueKind::String:
    case meta::ValueKind::Symbol:
    case meta::ValueKind::Type:
      key += "t" + value.Text;
      break;
    case meta::ValueKind::Aggregate:
    case meta::ValueKind::List:
      key += "a[";
      for (const meta::Value &element : value.Elements)
        append(key, element);
      key += "]";
      break;
    case meta::ValueKind::Code:
      key += "code";
      break;
    default:
      key += "h" + std::to_string(value.Handle);
      break;
    }
  }
};
} // namespace

llvm::Expected<meta::Value>
Sema::Impl::evaluateMetaFunctionValue(llvm::StringRef name,
                                      llvm::ArrayRef<meta::Value> args,
                                      TokenIndex location) {
  (void)location;
  std::string key = name.str();
  for (const meta::Value &argument : args) {
    key += ":";
    MetaValueKey::append(key, argument);
  }
  auto cached = MetaFunctionCache.find(key);
  if (cached != MetaFunctionCache.end())
    return cached->second;
  if (!ActiveMetaCalls.insert(key).second)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "recursive meta function '" + name.str() +
                                       "'");
  auto definitionIt = MetaFunctions.find(name);
  if (definitionIt == MetaFunctions.end()) {
    ActiveMetaCalls.erase(key);
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "unknown meta function '@" + name.str() +
                                       "'");
  }
  const MetaFunctionDef &definition = definitionIt->second;
  meta::FunctionDefinition function;
  function.Name = name.str();
  function.Tokens = definition.Tokens;
  function.ParamsBegin = definition.ParamsBegin;
  function.ParamsEnd = definition.ParamsEnd;
  function.BodyOpen = definition.BodyOpen;
  function.BodyClose = definition.BodyClose;
  auto parameters = meta::parseParameters(
      *definition.Tokens, definition.ParamsBegin, definition.ParamsEnd, false);
  if (!parameters) {
    ActiveMetaCalls.erase(key);
    return parameters.takeError();
  }
  function.Parameters = std::move(*parameters);
  // Determine the declared return category by scanning the header.
  uint32_t begin = definition.Begin.getRawEncoding();
  uint32_t end = definition.BodyOpen.getRawEncoding();
  bool sawDefine = false;
  for (uint32_t i = begin; i < end; ++i) {
    llvm::StringRef spelling = definition.Tokens->getSpelling(TokenIndex(i));
    if (spelling == "define") {
      sawDefine = true;
      continue;
    }
    if (!sawDefine)
      continue;
    if (definition.Tokens->getToken(TokenIndex(i)).Kind ==
        TokenKind::GlobalName)
      break;
    if (definition.Tokens->getToken(TokenIndex(i)).Kind !=
        TokenKind::Identifier)
      continue;
    unsigned bits = 0;
    if (spelling == "void") {
      function.ReturnKind = meta::ValueKind::Void;
    } else if (spelling == "code") {
      function.ReturnKind = meta::ValueKind::Code;
    } else if (spelling.starts_with("i") &&
               !spelling.drop_front().getAsInteger(10, bits)) {
      function.ReturnKind = meta::ValueKind::Integer;
      function.ReturnBits = bits;
    } else if (spelling == "float" || spelling == "double" ||
               spelling == "half" || spelling == "bfloat" ||
               spelling == "fp128" || spelling == "x86_fp80" ||
               spelling == "ppc_fp128") {
      function.ReturnKind = meta::ValueKind::Float;
    } else if (spelling == "str") {
      function.ReturnKind = meta::ValueKind::String;
    }
  }
  if (function.ReturnKind == meta::ValueKind::Integer &&
      llvm::all_of(args, [](const meta::Value &value) {
        return value.Kind == meta::ValueKind::Integer ||
               value.Kind == meta::ValueKind::String ||
               value.Kind == meta::ValueKind::List;
      })) {
    llvm::SmallVector<llvm::APInt, 4> integerArgs;
    for (const meta::Value &value : args) {
      if (value.Kind == meta::ValueKind::Integer)
        integerArgs.push_back(value.Integer);
      else
        integerArgs.push_back(llvm::APInt(64, meta::boxValue(value)));
    }
    if (auto evaluated =
            evaluateMetaFunctionJIT(definition, integerArgs,
                                    function.ReturnKind, function.ReturnBits)) {
      MetaFunctionCache[key] = meta::Value::integer(*evaluated);
      ActiveMetaCalls.erase(key);
      return MetaFunctionCache[key];
    }
  }
  CompileTimeRuntime runtime(*this, false);
  meta::Engine engine(runtime, Diagnostics);
  auto result = engine.execute(function, args);
  ActiveMetaCalls.erase(key);
  if (!result)
    return result.takeError();
  MetaFunctionCache[key] = *result;
  return *result;
}

llvm::Expected<meta::Value>
Sema::Impl::callCompileTime(llvm::StringRef callee,
                            llvm::ArrayRef<meta::Value> args,
                            TokenIndex location, bool allowBuilder) {
  std::string name = callee.str();
  if (llvm::StringRef(name).starts_with("@"))
    name.erase(0, 1);
  bool configBuiltin =
      llvm::StringSwitch<bool>(name)
          .Cases({"pllvm.cfg", "pllvm.cfg_value", "pllvm.llvm_version",
                  "pllvm.llvm_version_full", "pllvm.llvm_version_at_least",
                  "pllvm.target_triple", "pllvm.target_arch", "pllvm.target_os",
                  "pllvm.target_env", "pllvm.target_pointer_width",
                  "pllvm.target_cpu", "pllvm.target_feature", "pllvm.feature",
                  "pllvm.str_eq"},
                 true)
          .Default(false);
  if (configBuiltin) {
    auto stringArg = [&](size_t index) -> llvm::StringRef {
      return index < args.size() && args[index].Kind == meta::ValueKind::String
                 ? llvm::StringRef(args[index].Text)
                 : llvm::StringRef();
    };
    auto boolValue = [&](bool enabled) {
      return meta::Value::integer(llvm::APInt(1, enabled ? 1 : 0));
    };
    if (name == "pllvm.cfg")
      return boolValue(ConfigData.has(stringArg(0)));
    if (name == "pllvm.cfg_value") {
      auto value = ConfigData.get(stringArg(0));
      return meta::Value::text(meta::ValueKind::String,
                               value ? value->str() : std::string());
    }
    if (name == "pllvm.llvm_version")
      return meta::Value::integer(llvm::APInt(64, ConfigData.getLLVMVersion()));
    if (name == "pllvm.llvm_version_full")
      return meta::Value::text(meta::ValueKind::String,
                               ConfigData.getLLVMVersionFull().str());
    if (name == "pllvm.llvm_version_at_least") {
      if (args.empty() || args[0].Kind != meta::ValueKind::Integer)
        return llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            "llvm_version_at_least expects an integer");
      unsigned version = static_cast<unsigned>(args[0].Integer.getZExtValue());
      return boolValue(ConfigData.getLLVMVersion() >= version);
    }
    if (name == "pllvm.target_triple")
      return meta::Value::text(meta::ValueKind::String,
                               ConfigData.getTargetTriple().str());
    if (name == "pllvm.target_arch")
      return meta::Value::text(meta::ValueKind::String,
                               ConfigData.getArch().str());
    if (name == "pllvm.target_os")
      return meta::Value::text(meta::ValueKind::String,
                               ConfigData.getOS().str());
    if (name == "pllvm.target_env")
      return meta::Value::text(meta::ValueKind::String,
                               ConfigData.getEnvironment().str());
    if (name == "pllvm.target_pointer_width")
      return meta::Value::integer(
          llvm::APInt(64, ConfigData.getPointerWidth()));
    if (name == "pllvm.target_cpu")
      return meta::Value::text(meta::ValueKind::String,
                               ConfigData.getTargetCPU().str());
    if (name == "pllvm.target_feature")
      return boolValue(
          ConfigData.evaluate("target_feature(" + stringArg(0).str() + ")"));
    if (name == "pllvm.feature")
      return boolValue(
          ConfigData.evaluate("feature(" + stringArg(0).str() + ")"));
    if (name == "pllvm.str_eq")
      return boolValue(args.size() >= 2 &&
                       args[0].Kind == meta::ValueKind::String &&
                       args[1].Kind == meta::ValueKind::String &&
                       args[0].Text == args[1].Text);
  }
  if (MetaFunctions.count(name))
    return evaluateMetaFunctionValue(name, args, location);
  bool metaReflection =
      llvm::StringRef(name).starts_with("pllvm.meta.") || name == "pllvm.error";
  if (llvm::StringRef(name).starts_with("pllvm.")) {
    if (!allowBuilder && !metaReflection)
      return llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "builder intrinsic '@" + name +
              "' is not available in a pure meta function");
    llvm::SmallVector<ProcValue, 8> procArgs;
    for (const meta::Value &argument : args)
      procArgs.push_back(fromMetaValue(argument));
    ProcValue result = evalProcCallValues("@" + name, procArgs, location);
    return toMetaValue(result);
  }
  return evaluateMetaFunctionValue(name, args, location);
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
  TokenIndex location = cursor.getIndex();
  cursor.consume(TokenKind::RParen);
  return evalProcCallValues(callee, args, location);
}

Sema::Impl::ProcValue
Sema::Impl::evalProcCallValues(llvm::StringRef callee,
                               llvm::ArrayRef<ProcValue> arguments,
                               TokenIndex location) {
  ProcValue result;
  llvm::SmallVector<ProcValue, 8> args(arguments.begin(), arguments.end());
  (void)location;
  for (const ProcValue &argument : args) {
    bool valid = true;
    switch (argument.ValueKind) {
    case ProcValue::Kind::Type:
      valid = argument.ID < Module.Types.size();
      break;
    case ProcValue::Kind::Function:
      valid = argument.ID < Module.Functions.size();
      break;
    case ProcValue::Kind::Global:
      valid = argument.ID < Module.Globals.size();
      break;
    case ProcValue::Kind::Block:
      valid = argument.ID < Module.Blocks.size();
      break;
    case ProcValue::Kind::Value:
      valid = argument.ID < Module.Values.size();
      break;
    case ProcValue::Kind::Attribute:
      valid = argument.ID < Module.Attributes.size();
      break;
    case ProcValue::Kind::Metadata:
      valid = argument.ID < Module.Metadata.size();
      break;
    case ProcValue::Kind::DebugMetadata:
      valid = argument.ID < Module.DebugMetadata.size();
      break;
    case ProcValue::Kind::Alias:
      valid = argument.ID < Module.Aliases.size();
      break;
    default:
      break;
    }
    if (!valid) {
      error(DiagnosticID::err_builder, location,
            {"invalid compile-time handle"});
      return result;
    }
  }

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
        error(DiagnosticID::err_builder, location,
              {"meta reflection expects a type handle"});
        return result;
      }
      result.ValueKind = ProcValue::Kind::Integer;
      if (suffix == "type_size")
        result.Integer = llvm::APInt(64, getTypeSize(*type));
      else if (suffix == "type_align")
        result.Integer = llvm::APInt(64, getTypeAlign(*type));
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
        result.Integer = llvm::APInt(64, matches ? 1 : 0);
      }
      return result;
    }
    if (suffix == "struct_field_count" || suffix == "array_length" ||
        suffix == "function_param_count") {
      std::optional<semir::TypeId> type = typeArgument(0);
      if (!type) {
        error(DiagnosticID::err_builder, location,
              {"meta reflection expects a type handle"});
        return result;
      }
      const semir::Type &record = Module.Types.get(*type);
      result.ValueKind = ProcValue::Kind::Integer;
      if (suffix == "struct_field_count")
        result.Integer = llvm::APInt(
            64, record.Kind == semir::TypeKind::Struct ? record.Data1 : 0);
      else if (suffix == "array_length")
        result.Integer = llvm::APInt(
            64, record.Kind == semir::TypeKind::Array ? record.Data1 : 0);
      else
        result.Integer = llvm::APInt(
            64, record.Kind == semir::TypeKind::Function ? record.Data2 : 0);
      return result;
    }
    if (suffix == "struct_field_type") {
      std::optional<semir::TypeId> type = typeArgument(0);
      const semir::Type &record =
          type ? Module.Types.get(*type) : semir::Type();
      if (!type || args.size() < 2 || record.Kind != semir::TypeKind::Struct ||
          procInt(args[1]) >= record.Data1) {
        error(DiagnosticID::err_builder, location,
              {"struct_field_type expects a struct and a valid index"});
        return result;
      }
      return toHandle(Module.Types.getTypeList(record.Data0,
                                               record.Data1)[procInt(args[1])]);
    }
    if (suffix == "function_return_type" || suffix == "function_param_type") {
      std::optional<semir::TypeId> type = typeArgument(0);
      const semir::Type &record =
          type ? Module.Types.get(*type) : semir::Type();
      if (!type || record.Kind != semir::TypeKind::Function) {
        error(DiagnosticID::err_builder, location,
              {"meta reflection expects a function type"});
        return result;
      }
      if (suffix == "function_return_type")
        return toHandle(semir::TypeId(record.Data0));
      if (args.size() < 2 || procInt(args[1]) >= record.Data2) {
        error(DiagnosticID::err_builder, location,
              {"function_param_type expects a valid parameter index"});
        return result;
      }
      return toHandle(Module.Types.getTypeList(record.Data1,
                                               record.Data2)[procInt(args[1])]);
    }
    if (suffix == "type_kind") {
      std::optional<semir::TypeId> type = typeArgument(0);
      if (!type) {
        error(DiagnosticID::err_builder, location,
              {"meta reflection expects a type handle"});
        return result;
      }
      result.ValueKind = ProcValue::Kind::Integer;
      result.Integer =
          llvm::APInt(64, static_cast<uint32_t>(Module.Types.get(*type).Kind));
      return result;
    }
    if (suffix == "require_true" || suffix == "require_false") {
      if (args.empty() || args[0].ValueKind != ProcValue::Kind::Integer) {
        error(DiagnosticID::err_builder, location,
              {"meta require expects an integer condition"});
        return result;
      }
      bool expected = suffix == "require_true";
      if ((procInt(args[0]) != 0) != expected)
        error(DiagnosticID::err_builder, location, {"meta requirement failed"});
      return result;
    }
    if (suffix == "require_field_count" || suffix == "require_array_length" ||
        suffix == "require_param_count") {
      std::optional<semir::TypeId> type = typeArgument(0);
      if (!type || args.size() < 2 ||
          args[1].ValueKind != ProcValue::Kind::Integer) {
        error(DiagnosticID::err_builder, location,
              {"meta reflection check expects a type and an integer"});
        return result;
      }
      const semir::Type &record = Module.Types.get(*type);
      uint64_t actual = 0;
      if (suffix == "require_field_count")
        actual = record.Kind == semir::TypeKind::Struct ? record.Data1 : 0;
      else if (suffix == "require_array_length")
        actual = record.Kind == semir::TypeKind::Array ? record.Data1 : 0;
      else
        actual = record.Kind == semir::TypeKind::Function ? record.Data2 : 0;
      if (actual != procInt(args[1]))
        error(DiagnosticID::err_builder, location,
              {"meta reflection check failed: expected " +
               std::to_string(procInt(args[1])) + ", got " +
               std::to_string(actual)});
      return result;
    }
    if (suffix == "require_type_size" || suffix == "require_type_align") {
      std::optional<semir::TypeId> type = typeArgument(0);
      if (!type || args.size() < 2 ||
          args[1].ValueKind != ProcValue::Kind::Integer) {
        error(DiagnosticID::err_builder, location,
              {"meta reflection check expects a type and an integer"});
        return result;
      }
      uint64_t actual = suffix == "require_type_size" ? getTypeSize(*type)
                                                      : getTypeAlign(*type);
      if (actual != procInt(args[1])) {
        error(DiagnosticID::err_builder, location,
              {"meta reflection check failed: expected " +
               std::to_string(procInt(args[1])) + ", got " +
               std::to_string(actual)});
      }
      return result;
    }
    if (suffix == "error" || suffix == "warning") {
      std::string message =
          args.empty() ? "meta package diagnostic" : args[0].Text;
      if (suffix == "error")
        error(DiagnosticID::err_meta_diagnostic, location, {message});
      else
        Diagnostics.report(DiagnosticID::warn_meta_diagnostic,
                           this->syntax().Tokens.getLocation(location),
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
  if (callee == "@pllvm.error") {
    std::string message = args.empty() ? "compile-time error" : args[0].Text;
    error(DiagnosticID::err_meta_diagnostic, location, {message});
    return result;
  }
  if (callee == "@pllvm.verify_module") {
    llvm::LLVMContext context;
    LoweringOptions options;
    options.TargetTriple = Options.TargetTriple;
    if (options.TargetTriple.empty())
      options.TargetTriple = llvm::sys::getDefaultTargetTriple();
    options.DataLayout = Options.DataLayout;
    options.ModuleName = Module.ModulePath;
    auto lowered = lowerToLLVM(Module, context, options);
    result.ValueKind = ProcValue::Kind::Integer;
    if (!lowered) {
      std::string message = llvm::toString(lowered.takeError());
      error(DiagnosticID::err_builder, location, {"verify_module: " + message});
      result.Integer = llvm::APInt(64, 0);
    } else {
      result.Integer = llvm::APInt(64, 1);
    }
    return result;
  }
  if (callee == "@pllvm.current_block") {
    if (!ActiveProcBlock.isValid()) {
      error(DiagnosticID::err_builder, location,
            {"current_block is only available inside a function body"});
      return result;
    }
    result.ValueKind = ProcValue::Kind::Block;
    result.ID = ActiveProcBlock.getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.function_type") {
    if (!require(2)) {
      error(DiagnosticID::err_builder, location,
            {"function_type expects a result type and parameter list"});
      return result;
    }
    semir::TypeId returnType(args[0].ID);
    llvm::SmallVector<semir::TypeId, 0> params;
    if (args[1].ValueKind == ProcValue::Kind::List)
      for (uint64_t id : args[1].Elements)
        params.push_back(semir::TypeId(static_cast<uint32_t>(id)));
    bool varArg = args.size() > 2 && procInt(args[2]) != 0;
    return toHandle(Module.Types.addFunction(returnType, params, varArg));
  }
  if (callee == "@pllvm.function") {
    if (!require(3)) {
      error(DiagnosticID::err_builder, location,
            {"function expects a module, symbol, and function type"});
      return result;
    }
    semir::TypeId functionType(args[2].ID);
    std::string name = args[1].Text;
    if (FunctionNames.count(name)) {
      error(DiagnosticID::err_duplicate_definition, location, {name});
      return result;
    }
    semir::Function function;
    function.Name = Module.Names.add(name);
    function.Type = functionType;
    function.IsExternal = false;
    if (args.size() > 3 && args[3].ValueKind == ProcValue::Kind::Integer)
      function.Link = static_cast<semir::Linkage>(procInt(args[3]));
    if (args.size() > 4 && args[4].ValueKind == ProcValue::Kind::Integer)
      function.AddressSpace = static_cast<uint32_t>(procInt(args[4]));
    semir::FunctionId id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(function);
    FunctionNames[name] = id;
    result.ValueKind = ProcValue::Kind::Function;
    result.ID = id.getRawEncoding();
    return result;
  }
  auto debugArg = [&](size_t index) -> semir::DebugMetadataId {
    if (args.size() <= index ||
        args[index].ValueKind != ProcValue::Kind::DebugMetadata)
      return {};
    return semir::DebugMetadataId(args[index].ID);
  };
  auto debugString = [&](size_t index) -> llvm::StringRef {
    return args.size() > index ? llvm::StringRef(args[index].Text)
                               : llvm::StringRef();
  };
  auto debugInteger = [&](size_t index) -> uint32_t {
    return args.size() > index ? static_cast<uint32_t>(procInt(args[index]))
                               : 0;
  };
  if (callee == "@pllvm.di_file") {
    semir::DebugMetadata node;
    node.Kind = semir::DebugMetadataKind::File;
    node.Name = Module.Names.add(debugString(0));
    node.Directory = Module.Names.add(debugString(1));
    result.ValueKind = ProcValue::Kind::DebugMetadata;
    result.ID = Module.DebugMetadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.di_compile_unit") {
    semir::DebugMetadata node;
    node.Kind = semir::DebugMetadataKind::CompileUnit;
    node.File = debugArg(0);
    node.Producer = Module.Names.add(debugString(1));
    node.Language = debugInteger(2);
    node.IsOptimized = debugInteger(3) != 0;
    node.Flags = Module.Names.add(debugString(4));
    node.RuntimeVersion = debugInteger(5);
    node.EmissionKind = debugInteger(6);
    result.ValueKind = ProcValue::Kind::DebugMetadata;
    result.ID = Module.DebugMetadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.di_basic_type") {
    semir::DebugMetadata node;
    node.Kind = semir::DebugMetadataKind::BasicType;
    node.Name = Module.Names.add(debugString(0));
    node.SizeInBits = debugInteger(1);
    node.Encoding = debugInteger(2);
    node.FlagsBits = debugInteger(3);
    result.ValueKind = ProcValue::Kind::DebugMetadata;
    result.ID = Module.DebugMetadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.di_subroutine_type") {
    semir::DebugMetadata node;
    node.Kind = semir::DebugMetadataKind::SubroutineType;
    node.FlagsBits = debugInteger(1);
    if (!args.empty())
      for (uint64_t element : args[0].Elements)
        node.Elements.push_back(
            semir::DebugMetadataId(static_cast<uint32_t>(element)));
    result.ValueKind = ProcValue::Kind::DebugMetadata;
    result.ID = Module.DebugMetadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.di_composite_type") {
    semir::DebugMetadata node;
    node.Kind = semir::DebugMetadataKind::CompositeType;
    node.Tag = debugInteger(0);
    node.Scope = debugArg(1);
    node.Name = Module.Names.add(debugString(2));
    node.File = debugArg(3);
    node.Line = debugInteger(4);
    node.SizeInBits = debugInteger(5);
    node.AlignInBits = debugInteger(6);
    node.FlagsBits = debugInteger(7);
    if (args.size() > 8)
      for (uint64_t element : args[8].Elements)
        node.Elements.push_back(
            semir::DebugMetadataId(static_cast<uint32_t>(element)));
    result.ValueKind = ProcValue::Kind::DebugMetadata;
    result.ID = Module.DebugMetadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.di_member_type") {
    semir::DebugMetadata node;
    node.Kind = semir::DebugMetadataKind::MemberType;
    node.Scope = debugArg(0);
    node.Name = Module.Names.add(debugString(1));
    node.File = debugArg(2);
    node.Line = debugInteger(3);
    node.SizeInBits = debugInteger(4);
    node.AlignInBits = debugInteger(5);
    node.OffsetInBits = debugInteger(6);
    node.FlagsBits = debugInteger(7);
    node.Type = debugArg(8);
    result.ValueKind = ProcValue::Kind::DebugMetadata;
    result.ID = Module.DebugMetadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.di_derived_type") {
    semir::DebugMetadata node;
    node.Kind = semir::DebugMetadataKind::DerivedType;
    node.Tag = debugInteger(0);
    node.Base = debugArg(1);
    node.Name = Module.Names.add(debugString(2));
    node.File = debugArg(3);
    node.Line = debugInteger(4);
    node.SizeInBits = debugInteger(5);
    node.AlignInBits = debugInteger(6);
    node.FlagsBits = debugInteger(7);
    node.Scope = debugArg(8);
    result.ValueKind = ProcValue::Kind::DebugMetadata;
    result.ID = Module.DebugMetadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.di_subprogram") {
    semir::DebugMetadata node;
    node.Kind = semir::DebugMetadataKind::Subprogram;
    node.Scope = debugArg(0);
    node.Name = Module.Names.add(debugString(1));
    node.LinkageName = Module.Names.add(debugString(2));
    node.File = debugArg(3);
    node.Line = debugInteger(4);
    node.Type = debugArg(5);
    node.FlagsBits = debugInteger(7);
    node.SubprogramFlags = debugInteger(8);
    result.ValueKind = ProcValue::Kind::DebugMetadata;
    result.ID = Module.DebugMetadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.di_location") {
    semir::DebugMetadata node;
    node.Kind = semir::DebugMetadataKind::Location;
    node.Line = debugInteger(0);
    node.Column = debugInteger(1);
    node.Scope = debugArg(2);
    node.InlinedAt = debugArg(3);
    result.ValueKind = ProcValue::Kind::DebugMetadata;
    result.ID = Module.DebugMetadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.di_lexical_block") {
    semir::DebugMetadata node;
    node.Kind = semir::DebugMetadataKind::LexicalBlock;
    node.Scope = debugArg(0);
    node.File = debugArg(1);
    node.Line = debugInteger(2);
    node.Column = debugInteger(3);
    result.ValueKind = ProcValue::Kind::DebugMetadata;
    result.ID = Module.DebugMetadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.di_local_variable") {
    semir::DebugMetadata node;
    node.Kind = semir::DebugMetadataKind::LocalVariable;
    node.Scope = debugArg(0);
    node.Name = Module.Names.add(debugString(1));
    node.File = debugArg(2);
    node.Line = debugInteger(3);
    node.Type = debugArg(4);
    node.ArgNumber = debugInteger(5);
    node.FlagsBits = debugInteger(6);
    result.ValueKind = ProcValue::Kind::DebugMetadata;
    result.ID = Module.DebugMetadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.attach_subprogram") {
    if (args.size() < 2 || args[0].ValueKind != ProcValue::Kind::Function)
      return result;
    Module.Functions[args[0].ID].DebugSubprogram = debugArg(1);
    result.ValueKind = ProcValue::Kind::Invalid;
    return result;
  }
  if (callee == "@pllvm.attach_debug_location") {
    if (args.size() < 2 || args[1].ValueKind != ProcValue::Kind::DebugMetadata)
      return result;
    if (args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &value = Module.Values.get(semir::ValueId(args[0].ID));
      if (value.Kind == semir::ValueKind::Instruction)
        Module.Insts.getExtra(semir::InstId(value.Data)).DebugLocation =
            args[1].ID;
    }
    result.ValueKind = ProcValue::Kind::Invalid;
    return result;
  }
  if (callee == "@pllvm.finalize_debug_info") {
    result.ValueKind = ProcValue::Kind::Invalid;
    return result;
  }
  if (callee == "@pllvm.alias" || callee == "@pllvm.ifunc") {
    size_t base = args.size() >= 4 ? 1 : 0;
    if (args.size() < base + 3 ||
        args[base].ValueKind != ProcValue::Kind::Symbol ||
        args[base + 1].ValueKind != ProcValue::Kind::Type) {
      error(DiagnosticID::err_builder, location,
            {"alias expects a name, type, and target"});
      return result;
    }
    std::string name = args[base].Text;
    semir::TypeId type =
        semir::TypeId(static_cast<uint32_t>(args[base + 1].ID));
    semir::ConstantId aliasee;
    const ProcValue &target = args[base + 2];
    if (target.ValueKind == ProcValue::Kind::Value) {
      const semir::Value &value =
          Module.Values.get(semir::ValueId(static_cast<uint32_t>(target.ID)));
      if (value.Kind == semir::ValueKind::Constant)
        aliasee = semir::ConstantId(value.Data);
    } else if (target.ValueKind == ProcValue::Kind::Global &&
               target.ID < Module.Globals.size()) {
      aliasee = Module.Constants.addGlobal(type, semir::GlobalId(target.ID));
    } else if (target.ValueKind == ProcValue::Kind::Function &&
               target.ID < Module.Functions.size()) {
      aliasee =
          Module.Constants.addFunction(type, semir::FunctionId(target.ID));
    } else {
      auto function = FunctionNames.find(target.Text);
      auto global = GlobalNames.find(target.Text);
      if (function != FunctionNames.end())
        aliasee = Module.Constants.addFunction(type, function->second);
      else if (global != GlobalNames.end())
        aliasee = Module.Constants.addGlobal(type, global->second);
    }
    if (!aliasee.isValid()) {
      error(DiagnosticID::err_unknown_symbol, location, {target.Text});
      return result;
    }
    semir::Alias alias;
    alias.Name = Module.Names.add(name);
    alias.Type = type;
    alias.Aliasee = Module.Values.add(semir::ValueKind::Constant, type,
                                      aliasee.getRawEncoding());
    alias.IsIFunc = callee == "@pllvm.ifunc";
    Module.Aliases.push_back(alias);
    result.ValueKind = ProcValue::Kind::Alias;
    result.ID = Module.Aliases.size() - 1;
    return result;
  }
  if (callee == "@pllvm.metadata_string" || callee == "@pllvm.metadata_int" ||
      callee == "@pllvm.metadata_node") {
    semir::Metadata node;
    if (callee == "@pllvm.metadata_string") {
      node.Kind = semir::MetadataKind::String;
      node.Name = Module.Names.add(args.empty() ? "" : args[0].Text);
    } else if (callee == "@pllvm.metadata_int") {
      node.Kind = semir::MetadataKind::Integer;
      node.Data0 = 32;
      node.IntValue = args.empty() ? 0 : procInt(args[0]);
    } else {
      node.Kind = semir::MetadataKind::Node;
      if (!args.empty())
        for (uint64_t id : args[0].Elements)
          node.Operands.push_back(semir::MetadataId(static_cast<uint32_t>(id)));
    }
    result.ValueKind = ProcValue::Kind::Metadata;
    result.ID = Module.Metadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.attach_metadata") {
    if (!require(3) || args[1].ValueKind != ProcValue::Kind::String ||
        args[2].ValueKind != ProcValue::Kind::Metadata)
      return result;
    semir::MetadataId metadata(args[2].ID);
    std::string kind = args[1].Text;
    if (args[0].ValueKind == ProcValue::Kind::Function) {
      Module.Functions[args[0].ID].MetadataAttachments.push_back(
          {metadata, Module.Names.add(kind)});
    } else if (args[0].ValueKind == ProcValue::Kind::Global) {
      Module.Globals[args[0].ID].MetadataAttachments.push_back(
          {metadata, Module.Names.add(kind)});
    } else if (args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &value = Module.Values.get(semir::ValueId(args[0].ID));
      if (value.Kind == semir::ValueKind::Instruction)
        Module.Insts.addMetadataAttachment(semir::InstId(value.Data),
                                           {metadata, Module.Names.add(kind)});
    }
    result.ValueKind = ProcValue::Kind::Invalid;
    return result;
  }
  if (callee == "@pllvm.integer_type") {
    if (!require(1) || args[0].ValueKind != ProcValue::Kind::Integer)
      return result;
    return toHandle(
        Module.Types.addInteger(static_cast<unsigned>(procInt(args[0]))));
  }
  if (callee == "@pllvm.float_type") {
    if (!require(1) || args[0].ValueKind != ProcValue::Kind::Integer)
      return result;
    return toHandle(
        Module.Types.addFloat(static_cast<semir::FloatKind>(procInt(args[0]))));
  }
  if (callee == "@pllvm.pointer_type") {
    unsigned addressSpace = args.empty() ? 0 : procInt(args[0]);
    return toHandle(Module.Types.addPointer(addressSpace));
  }
  if (callee == "@pllvm.array_type") {
    if (!require(2) || args[0].ValueKind != ProcValue::Kind::Type ||
        args[1].ValueKind != ProcValue::Kind::Integer)
      return result;
    return toHandle(
        Module.Types.addArray(semir::TypeId(args[0].ID), procInt(args[1])));
  }
  if (callee == "@pllvm.vector_type") {
    if (!require(2) || args[0].ValueKind != ProcValue::Kind::Type ||
        args[1].ValueKind != ProcValue::Kind::Integer)
      return result;
    bool scalable = args.size() > 2 && procInt(args[2]) != 0;
    return toHandle(Module.Types.addVector(semir::TypeId(args[0].ID),
                                           procInt(args[1]), scalable));
  }
  if (callee == "@pllvm.struct_type") {
    if (!require(2) || args[0].ValueKind != ProcValue::Kind::List ||
        args[1].ValueKind != ProcValue::Kind::Integer)
      return result;
    llvm::SmallVector<semir::TypeId, 0> fields;
    for (uint64_t id : args[0].Elements)
      fields.push_back(semir::TypeId(static_cast<uint32_t>(id)));
    return toHandle(
        Module.Types.addStruct(fields, procInt(args[1]) != 0, semir::NameId()));
  }
  if (callee == "@pllvm.global") {
    if (!require(3) || args[1].ValueKind != ProcValue::Kind::Symbol ||
        args[2].ValueKind != ProcValue::Kind::Type)
      return result;
    std::string name = args[1].Text;
    if (GlobalNames.count(name)) {
      error(DiagnosticID::err_duplicate_definition, location, {name});
      return result;
    }
    semir::Global global;
    global.Name = Module.Names.add(name);
    global.Type = semir::TypeId(args[2].ID);
    global.Link = semir::Linkage::External;
    if (args.size() > 3 && args[3].ValueKind == ProcValue::Kind::Integer)
      global.Link = static_cast<semir::Linkage>(procInt(args[3]));
    if (args.size() > 4 && args[4].ValueKind == ProcValue::Kind::Integer)
      global.AddressSpace = static_cast<uint32_t>(procInt(args[4]));
    global.IsConstant = args.size() > 5 && procInt(args[5]) != 0;
    if (args.size() > 6 && args[6].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &initializer =
          Module.Values.get(semir::ValueId(static_cast<uint32_t>(args[6].ID)));
      if (initializer.Kind == semir::ValueKind::Constant)
        global.Init = semir::ConstantId(initializer.Data);
    }
    if (args.size() > 7 && procInt(args[7]) != 0) {
      global.IsDeclaration = true;
      global.Init = semir::ConstantId();
    }
    if (!global.Init.isValid())
      global.Init =
          Module.Constants.addSimple(semir::ConstantKind::Zero, global.Type);
    semir::GlobalId id(static_cast<uint32_t>(Module.Globals.size()));
    Module.Globals.push_back(global);
    GlobalNames[name] = id;
    result.ValueKind = ProcValue::Kind::Global;
    result.ID = id.getRawEncoding();
    return result;
  }
  auto propertyHandle = [&](size_t index, ProcValue::Kind kind) -> bool {
    return args.size() > index && args[index].ValueKind == kind;
  };
  if (callee == "@pllvm.set_function_linkage" ||
      callee == "@pllvm.set_function_visibility" ||
      callee == "@pllvm.set_function_calling_conv" ||
      callee == "@pllvm.set_function_dso_local" ||
      callee == "@pllvm.set_function_unnamed_addr") {
    if (!propertyHandle(0, ProcValue::Kind::Function) ||
        !propertyHandle(1, ProcValue::Kind::Integer)) {
      error(DiagnosticID::err_builder, location, {});
      return result;
    }
    semir::Function &function = Module.Functions[args[0].ID];
    uint32_t value = static_cast<uint32_t>(procInt(args[1]));
    auto invalidEnum = [&](uint32_t limit) {
      if (value <= limit)
        return false;
      error(DiagnosticID::err_builder, location, {"enum value out of range"});
      return true;
    };
    if (callee == "@pllvm.set_function_linkage" && invalidEnum(10))
      return result;
    if (callee == "@pllvm.set_function_visibility" && invalidEnum(2))
      return result;
    if (callee == "@pllvm.set_function_dso_local" && invalidEnum(1))
      return result;
    if (callee == "@pllvm.set_function_unnamed_addr" && invalidEnum(2))
      return result;
    if (callee == "@pllvm.set_function_linkage")
      function.Link = static_cast<semir::Linkage>(value);
    else if (callee == "@pllvm.set_function_visibility")
      function.Vis = static_cast<semir::Visibility>(value);
    else if (callee == "@pllvm.set_function_calling_conv")
      function.CC = static_cast<semir::CallingConv>(value);
    else if (callee == "@pllvm.set_function_dso_local")
      function.DsoLocal = value != 0;
    else
      function.UnnamedAddr = static_cast<uint8_t>(value);
    result.ValueKind = ProcValue::Kind::Invalid;
    return result;
  }
  if (callee == "@pllvm.set_global_linkage" ||
      callee == "@pllvm.set_global_visibility" ||
      callee == "@pllvm.set_global_thread_local" ||
      callee == "@pllvm.set_global_dso_local" ||
      callee == "@pllvm.set_global_unnamed_addr" ||
      callee == "@pllvm.set_global_alignment") {
    if (!propertyHandle(0, ProcValue::Kind::Global)) {
      error(DiagnosticID::err_builder, location, {});
      return result;
    }
    semir::Global &global = Module.Globals[args[0].ID];
    uint32_t value =
        args.size() > 1 ? static_cast<uint32_t>(procInt(args[1])) : 0;
    auto invalidEnum = [&](uint32_t limit) {
      if (value <= limit)
        return false;
      error(DiagnosticID::err_builder, location, {"enum value out of range"});
      return true;
    };
    if (callee == "@pllvm.set_global_linkage" && invalidEnum(10))
      return result;
    if (callee == "@pllvm.set_global_visibility" && invalidEnum(2))
      return result;
    if (callee == "@pllvm.set_global_dso_local" && invalidEnum(1))
      return result;
    if (callee == "@pllvm.set_global_unnamed_addr" && invalidEnum(2))
      return result;
    if (callee == "@pllvm.set_global_linkage")
      global.Link = static_cast<semir::Linkage>(value);
    else if (callee == "@pllvm.set_global_visibility")
      global.Vis = static_cast<semir::Visibility>(value);
    else if (callee == "@pllvm.set_global_thread_local") {
      global.IsThreadLocal = value != 0;
      global.TLS =
          static_cast<semir::TLSModel>(args.size() > 2 ? procInt(args[2]) : 0);
    } else if (callee == "@pllvm.set_global_dso_local")
      global.DsoLocal = value != 0;
    else if (callee == "@pllvm.set_global_unnamed_addr")
      global.UnnamedAddr = static_cast<uint8_t>(value);
    else
      global.Alignment = value;
    result.ValueKind = ProcValue::Kind::Invalid;
    return result;
  }
  auto symbolText = [&](size_t index) -> llvm::StringRef {
    if (args.size() <= index)
      return llvm::StringRef();
    return args[index].Text;
  };
  auto constantValue = [&](size_t index) -> semir::ConstantId {
    if (args.size() <= index || args[index].ValueKind != ProcValue::Kind::Value)
      return {};
    const semir::Value &value = Module.Values.get(
        semir::ValueId(static_cast<uint32_t>(args[index].ID)));
    if (value.Kind != semir::ValueKind::Constant)
      return {};
    return semir::ConstantId(value.Data);
  };
  if (callee == "@pllvm.set_function_partition") {
    if (require(2) && propertyHandle(0, ProcValue::Kind::Function)) {
      Module.Functions[args[0].ID].Partition = Module.Names.add(symbolText(1));
    }
    return result;
  }
  if (callee == "@pllvm.set_function_dll_storage") {
    if (require(2) && propertyHandle(0, ProcValue::Kind::Function))
      Module.Functions[args[0].ID].DLLStorage =
          static_cast<semir::DLLStorageClass>(procInt(args[1]));
    return result;
  }
  if (callee == "@pllvm.set_function_personality") {
    if (require(2) && propertyHandle(0, ProcValue::Kind::Function))
      Module.Functions[args[0].ID].Personality =
          Module.Names.add(symbolText(1));
    return result;
  }
  if (callee == "@pllvm.set_function_gc") {
    if (require(2) && propertyHandle(0, ProcValue::Kind::Function))
      Module.Functions[args[0].ID].GC = Module.Names.add(symbolText(1));
    return result;
  }
  if (callee == "@pllvm.set_function_prefix_data" ||
      callee == "@pllvm.set_function_prologue_data") {
    if (require(2) && propertyHandle(0, ProcValue::Kind::Function)) {
      semir::ConstantId constant = constantValue(1);
      if (constant.isValid()) {
        if (callee == "@pllvm.set_function_prefix_data")
          Module.Functions[args[0].ID].PrefixData = constant;
        else
          Module.Functions[args[0].ID].PrologueData = constant;
      }
    }
    return result;
  }
  if (callee == "@pllvm.set_function_alignment" ||
      callee == "@pllvm.set_function_preferred_alignment") {
    if (require(2) && propertyHandle(0, ProcValue::Kind::Function))
      (void)procInt(args[1]);
    return result;
  }
  if (callee == "@pllvm.set_function_target_cpu" ||
      callee == "@pllvm.set_function_target_features" ||
      callee == "@pllvm.set_function_tune_cpu") {
    if (require(2) && propertyHandle(0, ProcValue::Kind::Function)) {
      semir::Function &function = Module.Functions[args[0].ID];
      semir::NameId name = Module.Names.add(symbolText(1));
      if (callee == "@pllvm.set_function_target_cpu")
        function.TargetCpu = name;
      else if (callee == "@pllvm.set_function_target_features")
        function.TargetFeatures = name;
      else
        function.TuneCpu = name;
    }
    return result;
  }
  if (callee == "@pllvm.set_global_partition") {
    if (require(2) && propertyHandle(0, ProcValue::Kind::Global))
      Module.Globals[args[0].ID].Partition = Module.Names.add(symbolText(1));
    return result;
  }
  if (callee == "@pllvm.set_global_dll_storage") {
    if (require(2) && propertyHandle(0, ProcValue::Kind::Global))
      Module.Globals[args[0].ID].DLLStorage =
          static_cast<semir::DLLStorageClass>(procInt(args[1]));
    return result;
  }
  if (callee.starts_with("@pllvm.set_alias_")) {
    if (!require(1) || args[0].ValueKind != ProcValue::Kind::Alias ||
        args[0].ID >= Module.Aliases.size()) {
      error(DiagnosticID::err_builder, location,
            {"alias property expects an alias handle"});
      return result;
    }
    semir::Alias &alias = Module.Aliases[args[0].ID];
    if (callee == "@pllvm.set_alias_linkage")
      alias.Link = static_cast<semir::Linkage>(procInt(args[1]));
    else if (callee == "@pllvm.set_alias_visibility")
      alias.Vis = static_cast<semir::Visibility>(procInt(args[1]));
    else if (callee == "@pllvm.set_alias_dso_local")
      alias.DsoLocal = procInt(args[1]) != 0;
    else if (callee == "@pllvm.set_alias_unnamed_addr")
      alias.UnnamedAddr = static_cast<uint8_t>(procInt(args[1]));
    else if (callee == "@pllvm.set_alias_partition")
      alias.Partition = Module.Names.add(symbolText(1));
    else if (callee == "@pllvm.set_alias_thread_local") {
      alias.IsThreadLocal = procInt(args[1]) != 0;
      if (alias.IsThreadLocal && args.size() > 2)
        alias.TLS = static_cast<semir::TLSModel>(procInt(args[2]));
    }
    return result;
  }
  auto addAttribute = [&](semir::Attribute attribute) -> ProcValue {
    Module.Attributes.add(attribute);
    ProcValue value;
    value.ValueKind = ProcValue::Kind::Attribute;
    value.ID = Module.Attributes.size() - 1;
    return value;
  };
  if (callee.starts_with("@pllvm.attribute_")) {
    semir::Attribute attribute;
    if (callee == "@pllvm.attribute_enum") {
      attribute.Kind = semir::AttributeKind::Enum;
      attribute.Name = Module.Names.add(symbolText(0));
    } else if (callee == "@pllvm.attribute_string") {
      attribute.Kind = semir::AttributeKind::String;
      attribute.Name = Module.Names.add(symbolText(0));
      attribute.Text = Module.Names.add(symbolText(1));
    } else if (callee == "@pllvm.attribute_int") {
      attribute.Name = Module.Names.add(symbolText(0));
      uint64_t number = args.size() > 1 ? procInt(args[1]) : 0;
      llvm::StringRef name = symbolText(0);
      if (name == "align") {
        attribute.Kind = semir::AttributeKind::Alignment;
        attribute.Value = number;
      } else if (name == "stackalign") {
        attribute.Kind = semir::AttributeKind::StackAlignment;
        attribute.Value = number;
      } else if (name == "dereferenceable") {
        attribute.Kind = semir::AttributeKind::Dereferenceable;
        attribute.Value = number;
      } else if (name == "dereferenceable_or_null") {
        attribute.Kind = semir::AttributeKind::DereferenceableOrNull;
        attribute.Value = number;
      } else if (name == "allocsize") {
        attribute.Kind = semir::AttributeKind::AllocSize;
        attribute.Value = number;
      } else if (name == "nofpclass") {
        attribute.Kind = semir::AttributeKind::NoFPClass;
        attribute.Data0 = static_cast<uint32_t>(number);
      } else if (name == "uwtable") {
        attribute.Kind = semir::AttributeKind::UWTable;
        attribute.Value = number;
      } else if (name == "memory") {
        attribute.Kind = semir::AttributeKind::Memory;
        attribute.Data0 = static_cast<uint32_t>(number);
      } else {
        attribute.Kind = semir::AttributeKind::Integer;
        attribute.Value = number;
      }
    } else if (callee == "@pllvm.attribute_type") {
      attribute.Kind = semir::AttributeKind::Type;
      attribute.Name = Module.Names.add(symbolText(0));
      if (args.size() > 1 && args[1].ValueKind == ProcValue::Kind::Type)
        attribute.Type = semir::TypeId(static_cast<uint32_t>(args[1].ID));
      llvm::StringRef name = symbolText(0);
      if (name == "byval")
        attribute.Kind = semir::AttributeKind::ByVal;
      else if (name == "byref")
        attribute.Kind = semir::AttributeKind::ByRef;
      else if (name == "sret")
        attribute.Kind = semir::AttributeKind::StructRet;
      else if (name == "preallocated")
        attribute.Kind = semir::AttributeKind::Preallocated;
      else if (name == "inalloca")
        attribute.Kind = semir::AttributeKind::InAlloca;
      else if (name == "elementtype")
        attribute.Kind = semir::AttributeKind::ElementType;
      else if (name == "initializes")
        attribute.Kind = semir::AttributeKind::Initializes;
    } else {
      error(DiagnosticID::err_builder, location,
            {"unknown attribute constructor"});
      return result;
    }
    result = addAttribute(std::move(attribute));
    return result;
  }
  if (callee == "@pllvm.attribute_memory") {
    semir::Attribute attribute;
    attribute.Kind = semir::AttributeKind::Memory;
    attribute.Data0 =
        static_cast<uint32_t>(args.empty() ? 0 : procInt(args[0]));
    return addAttribute(std::move(attribute));
  }
  if (callee == "@pllvm.attribute_captures") {
    semir::Attribute attribute;
    attribute.Kind = semir::AttributeKind::Captures;
    uint32_t other = args.empty() ? 0 : static_cast<uint32_t>(procInt(args[0]));
    uint32_t ret =
        args.size() > 1 ? static_cast<uint32_t>(procInt(args[1])) : 0;
    attribute.Data0 = (other << 4) | ret;
    return addAttribute(std::move(attribute));
  }
  if (callee == "@pllvm.attribute_allocsize") {
    semir::Attribute attribute;
    attribute.Kind = semir::AttributeKind::AllocSize;
    if (!args.empty()) {
      attribute.Value = procInt(args[0]);
      if (args.size() > 1)
        attribute.Values.push_back(procInt(args[1]));
    }
    return addAttribute(std::move(attribute));
  }
  if (callee == "@pllvm.attribute_vscale_range") {
    semir::Attribute attribute;
    attribute.Kind = semir::AttributeKind::VScaleRange;
    attribute.Value = args.empty() ? 0 : procInt(args[0]);
    if (args.size() > 1)
      attribute.Values.push_back(procInt(args[1]));
    return addAttribute(std::move(attribute));
  }
  if (callee == "@pllvm.attribute_range") {
    semir::Attribute attribute;
    attribute.Kind = semir::AttributeKind::Range;
    attribute.Type = Module.Types.addInteger(64);
    attribute.Text = Module.Names.add(
        std::to_string(args.empty() ? 0 : procInt(args[0])) + " " +
        std::to_string(args.size() > 1 ? procInt(args[1]) : 0));
    return addAttribute(std::move(attribute));
  }
  if (callee == "@pllvm.attribute_dead_on_return") {
    semir::Attribute attribute;
    attribute.Kind = semir::AttributeKind::DeadOnReturn;
    return addAttribute(std::move(attribute));
  }
  if (callee == "@pllvm.attribute_allockind") {
    semir::Attribute attribute;
    attribute.Kind = semir::AttributeKind::AllocKind;
    attribute.Text = Module.Names.add(symbolText(0));
    return addAttribute(std::move(attribute));
  }
  if (callee == "@pllvm.attribute_initializes") {
    semir::Attribute attribute;
    attribute.Kind = semir::AttributeKind::Initializes;
    attribute.Text = Module.Names.add(symbolText(0));
    return addAttribute(std::move(attribute));
  }
  if (callee == "@pllvm.attribute_denormal") {
    semir::Attribute attribute;
    attribute.Kind = semir::AttributeKind::DenormalFPEnv;
    attribute.Name = Module.Names.add(symbolText(0));
    attribute.Text = Module.Names.add(symbolText(1));
    return addAttribute(std::move(attribute));
  }
  if (callee == "@pllvm.add_function_attr" ||
      callee == "@pllvm.add_return_attr" || callee == "@pllvm.add_param_attr" ||
      callee == "@pllvm.add_global_attr") {
    if (!require(2) ||
        (args[0].ValueKind != ProcValue::Kind::Function &&
         args[0].ValueKind != ProcValue::Kind::Global) ||
        args[1].ValueKind != ProcValue::Kind::Attribute) {
      error(DiagnosticID::err_builder, location,
            {"attribute attachment expects a function or global and an "
             "attribute"});
      return result;
    }
    semir::AttributeId attribute(static_cast<uint32_t>(args[1].ID));
    if (callee == "@pllvm.add_function_attr")
      Module.Functions[args[0].ID].Attributes.push_back(attribute);
    else if (callee == "@pllvm.add_return_attr")
      Module.Functions[args[0].ID].ReturnAttributes.push_back(attribute);
    else if (callee == "@pllvm.add_param_attr") {
      if (args.size() > 2) {
        size_t parameter = procInt(args[2]);
        semir::Function &function = Module.Functions[args[0].ID];
        if (parameter >= function.ParamAttributes.size())
          function.ParamAttributes.resize(parameter + 1);
        function.ParamAttributes[parameter].push_back(attribute);
      }
    } else {
      Module.Globals[args[0].ID].Attributes.push_back(attribute);
    }
    return result;
  }
  if (callee == "@pllvm.add_call_site_attr") {
    if (require(2) && args[0].ValueKind == ProcValue::Kind::Value &&
        args[1].ValueKind == ProcValue::Kind::Attribute) {
      const semir::Value &value = Module.Values.get(semir::ValueId(args[0].ID));
      if (value.Kind == semir::ValueKind::Instruction)
        Module.Insts.addAttribute(
            semir::InstId(value.Data),
            semir::AttributeId(static_cast<uint32_t>(args[1].ID)));
    }
    return result;
  }
  if (callee == "@pllvm.add_operand_bundle") {
    if (require(3) && args[0].ValueKind == ProcValue::Kind::Value &&
        args[2].ValueKind == ProcValue::Kind::List) {
      const semir::Value &value = Module.Values.get(semir::ValueId(args[0].ID));
      if (value.Kind == semir::ValueKind::Instruction) {
        llvm::SmallVector<semir::ValueId, 4> inputs;
        for (uint64_t id : args[2].Elements)
          inputs.push_back(semir::ValueId(static_cast<uint32_t>(id)));
        Module.Insts.addOperandBundle(semir::InstId(value.Data),
                                      Module.Names.add(symbolText(1)), inputs);
      }
    }
    return result;
  }
  if (callee == "@pllvm.function_attr_count" ||
      callee == "@pllvm.return_attr_count" ||
      callee == "@pllvm.param_attr_count" ||
      callee == "@pllvm.global_attr_count") {
    if (!require(1))
      return result;
    llvm::ArrayRef<semir::AttributeId> attributes;
    if (callee == "@pllvm.global_attr_count") {
      attributes = Module.Globals[args[0].ID].Attributes;
    } else {
      semir::Function &function = Module.Functions[args[0].ID];
      if (callee == "@pllvm.function_attr_count")
        attributes = function.Attributes;
      else if (callee == "@pllvm.return_attr_count")
        attributes = function.ReturnAttributes;
      else if (args.size() > 1) {
        size_t parameter = procInt(args[1]);
        if (parameter < function.ParamAttributes.size())
          attributes = function.ParamAttributes[parameter];
      }
    }
    result.ValueKind = ProcValue::Kind::Integer;
    result.Integer = llvm::APInt(64, attributes.size());
    return result;
  }
  if (callee == "@pllvm.function_attr" || callee == "@pllvm.return_attr" ||
      callee == "@pllvm.param_attr" || callee == "@pllvm.global_attr") {
    if (!require(2))
      return result;
    llvm::ArrayRef<semir::AttributeId> attributes;
    if (callee == "@pllvm.global_attr") {
      attributes = Module.Globals[args[0].ID].Attributes;
    } else {
      semir::Function &function = Module.Functions[args[0].ID];
      if (callee == "@pllvm.function_attr")
        attributes = function.Attributes;
      else if (callee == "@pllvm.return_attr")
        attributes = function.ReturnAttributes;
      else {
        size_t parameter = args.size() > 2 ? procInt(args[1]) : 0;
        size_t index = args.size() > 2 ? procInt(args[2]) : procInt(args[1]);
        if (parameter < function.ParamAttributes.size() &&
            index < function.ParamAttributes[parameter].size())
          attributes = function.ParamAttributes[parameter];
        if (index >= attributes.size())
          return result;
        result.ValueKind = ProcValue::Kind::Attribute;
        result.ID = attributes[index].getRawEncoding();
        return result;
      }
    }
    size_t index = args.size() > 1 ? procInt(args[1]) : 0;
    if (index < attributes.size()) {
      result.ValueKind = ProcValue::Kind::Attribute;
      result.ID = attributes[index].getRawEncoding();
    }
    return result;
  }
  if (callee == "@pllvm.constant_apint" ||
      callee == "@pllvm.constant_float_bits") {
    if (!require(2) || args[0].ValueKind != ProcValue::Kind::Type)
      return result;
    semir::TypeId type(static_cast<uint32_t>(args[0].ID));
    semir::ConstantId constant;
    if (callee == "@pllvm.constant_apint") {
      unsigned bits = 64;
      if (Module.Types.get(type).Kind == semir::TypeKind::Integer ||
          Module.Types.get(type).Kind == semir::TypeKind::Byte)
        bits = Module.Types.get(type).Data0;
      llvm::StringRef text = symbolText(1);
      if (text.starts_with("0x") || text.starts_with("0X"))
        text = text.drop_front(2);
      constant = Module.Constants.addInteger(type, llvm::APInt(bits, text, 16));
    } else {
      unsigned width =
          args.size() > 2 ? static_cast<unsigned>(procInt(args[2])) : 64;
      llvm::APInt bits(width ? width : 64, procInt(args[1]));
      const semir::Type &typeRecord = Module.Types.get(type);
      if (typeRecord.Kind != semir::TypeKind::Float) {
        error(DiagnosticID::err_builder, location,
              {"constant_float_bits requires a floating-point type"});
        return result;
      }
      llvm::APFloat value(
          getFloatSemantics(static_cast<semir::FloatKind>(typeRecord.Data0)),
          bits);
      constant = Module.Constants.addFloat(type, value);
    }
    semir::ValueId value = Module.Values.add(semir::ValueKind::Constant, type,
                                             constant.getRawEncoding());
    result.ValueKind = ProcValue::Kind::Value;
    result.ID = value.getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.constant_int" || callee == "@pllvm.constant_zero" ||
      callee == "@pllvm.undef" || callee == "@pllvm.poison") {
    if (!require(1) || args[0].ValueKind != ProcValue::Kind::Type)
      return result;
    semir::TypeId type(args[0].ID);
    semir::ConstantId constant;
    if (callee == "@pllvm.constant_int") {
      uint64_t value = args.size() > 1 ? procInt(args[1]) : 0;
      unsigned bits = Module.Types.get(type).Kind == semir::TypeKind::Integer
                          ? Module.Types.get(type).Data0
                          : 64;
      constant = Module.Constants.addInteger(type, llvm::APInt(bits, value));
    } else if (callee == "@pllvm.constant_zero") {
      constant = Module.Constants.addSimple(semir::ConstantKind::Zero, type);
    } else if (callee == "@pllvm.undef") {
      constant = Module.Constants.addSimple(semir::ConstantKind::Undef, type);
    } else {
      constant = Module.Constants.addSimple(semir::ConstantKind::Poison, type);
    }
    semir::ValueId value = Module.Values.add(semir::ValueKind::Constant, type,
                                             constant.getRawEncoding());
    result.ValueKind = ProcValue::Kind::Value;
    result.ID = value.getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.block") {
    if (!require(2)) {
      error(DiagnosticID::err_builder, location,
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
      error(DiagnosticID::err_builder, location,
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
    resolveDeferredLocal(functionId, name, value);
    return result;
  }
  auto blockArg = [&](size_t index) -> semir::BlockId {
    return semir::BlockId(static_cast<uint32_t>(args[index].ID));
  };
  auto valueArg = [&](size_t index) -> semir::ValueId {
    if (args[index].ValueKind == ProcValue::Kind::Block)
      return Module.Values.add(semir::ValueKind::BasicBlock, Module.LabelType,
                               static_cast<uint32_t>(args[index].ID));
    return semir::ValueId(static_cast<uint32_t>(args[index].ID));
  };
  auto typeArg = [&](size_t index) -> semir::TypeId {
    return semir::TypeId(static_cast<uint32_t>(args[index].ID));
  };
  auto coerceValue = [&](size_t index, semir::TypeId type) -> semir::ValueId {
    if (args[index].ValueKind == ProcValue::Kind::Value)
      return valueArg(index);
    if (args[index].ValueKind == ProcValue::Kind::Block)
      return valueArg(index);
    if (args[index].ValueKind == ProcValue::Kind::Integer) {
      unsigned bits = 64;
      if (type.isValid() &&
          Module.Types.get(type).Kind == semir::TypeKind::Integer)
        bits = Module.Types.get(type).Data0;
      semir::ConstantId constant = Module.Constants.addInteger(
          type, args[index].Integer.sextOrTrunc(bits));
      return Module.Values.add(semir::ValueKind::Constant, type,
                               constant.getRawEncoding());
    }
    if (args[index].ValueKind == ProcValue::Kind::Float) {
      semir::ConstantId constant =
          Module.Constants.addFloat(type, args[index].Float);
      return Module.Values.add(semir::ValueKind::Constant, type,
                               constant.getRawEncoding());
    }
    if (args[index].ValueKind == ProcValue::Kind::Global) {
      uint32_t id = static_cast<uint32_t>(args[index].ID);
      if (id >= Module.Globals.size())
        return {};
      semir::TypeId pointerType =
          type.isValid() ? type : Module.Types.addPointer(0);
      semir::ConstantId constant =
          Module.Constants.addGlobal(pointerType, semir::GlobalId(id));
      return Module.Values.add(semir::ValueKind::Constant, pointerType,
                               constant.getRawEncoding());
    }
    if (args[index].ValueKind == ProcValue::Kind::Function) {
      uint32_t id = static_cast<uint32_t>(args[index].ID);
      if (id >= Module.Functions.size())
        return {};
      semir::TypeId pointerType =
          type.isValid() ? type : Module.Types.addPointer(0);
      semir::ConstantId constant =
          Module.Constants.addFunction(pointerType, semir::FunctionId(id));
      return Module.Values.add(semir::ValueKind::Constant, pointerType,
                               constant.getRawEncoding());
    }
    if (args[index].ValueKind == ProcValue::Kind::Symbol) {
      llvm::StringRef name = args[index].Text;
      auto global = GlobalNames.find(name);
      if (global != GlobalNames.end()) {
        uint32_t id = global->second.getRawEncoding();
        semir::TypeId pointerType =
            type.isValid() ? type : Module.Types.addPointer(0);
        semir::ConstantId constant =
            Module.Constants.addGlobal(pointerType, semir::GlobalId(id));
        return Module.Values.add(semir::ValueKind::Constant, pointerType,
                                 constant.getRawEncoding());
      }
      auto function = FunctionNames.find(name);
      if (function != FunctionNames.end()) {
        uint32_t id = function->second.getRawEncoding();
        semir::TypeId pointerType =
            type.isValid() ? type : Module.Types.addPointer(0);
        semir::ConstantId constant =
            Module.Constants.addFunction(pointerType, semir::FunctionId(id));
        return Module.Values.add(semir::ValueKind::Constant, pointerType,
                                 constant.getRawEncoding());
      }
    }
    return {};
  };
  auto stringArg = [&](size_t index) -> llvm::StringRef {
    return index < args.size() ? llvm::StringRef(args[index].Text)
                               : llvm::StringRef();
  };
  auto trailingFlags = [&](size_t index) -> uint16_t {
    if (args.size() <= index ||
        args[index].ValueKind != ProcValue::Kind::Integer)
      return 0;
    return static_cast<uint16_t>(procInt(args[index]));
  };
  auto trailingName = [&](size_t index) -> llvm::StringRef {
    if (args.size() <= index ||
        args[index].ValueKind != ProcValue::Kind::String)
      return llvm::StringRef();
    return args[index].Text;
  };

  // Integer and floating-point binary operations share the
  // (block, lhs, rhs, [flags], [name]) calling convention.
  {
    struct BinaryOperation {
      llvm::StringRef Name;
      semir::Opcode Op;
    };
    static const BinaryOperation operations[] = {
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
    for (const BinaryOperation &operation : operations) {
      if (callee != ("@pllvm." + operation.Name).str())
        continue;
      bool unary = operation.Op == semir::Opcode::FNeg;
      if (!require(unary ? 2 : 3) ||
          args[0].ValueKind != ProcValue::Kind::Block) {
        error(DiagnosticID::err_builder, location,
              {("'" + operation.Name +
                "' expects a block, operands, and an optional name")
                   .str()});
        return result;
      }
      semir::BlockId block = blockArg(0);
      semir::ValueId lhs = valueArg(1);
      llvm::SmallVector<semir::ValueId, 2> operands{lhs};
      size_t next = 2;
      if (!unary) {
        operands.push_back(valueArg(2));
        next = 3;
      }
      uint16_t flags = trailingFlags(next);
      if (flags)
        ++next;
      llvm::StringRef name = trailingName(next);
      semir::TypeId type = Module.Values.get(lhs).Type;
      return emitProcInstruction(block, operation.Op, type, operands, location,
                                 flags, 0, 0, 0, 0, 0, 0, 0, 0, name);
    }
  }

  if (callee == "@pllvm.icmp" || callee == "@pllvm.fcmp") {
    if (!require(3) || args[0].ValueKind != ProcValue::Kind::Block) {
      error(DiagnosticID::err_builder, location,
            {"comparison expects a block, predicate, and operands"});
      return result;
    }
    bool floatPredicate = callee == "@pllvm.fcmp";
    std::optional<unsigned> resolvedPredicate;
    if (args[1].ValueKind == ProcValue::Kind::Integer) {
      uint64_t raw = procInt(args[1]);
      if ((floatPredicate && (raw < 10 || raw > 25)) ||
          (!floatPredicate && raw > 9)) {
        error(DiagnosticID::err_builder, location,
              {"invalid comparison predicate encoding"});
        return result;
      }
      resolvedPredicate = static_cast<unsigned>(raw);
    } else {
      resolvedPredicate = getPredicate(args[1].Text, floatPredicate);
    }
    if (!resolvedPredicate) {
      error(DiagnosticID::err_invalid_instruction, location,
            {"invalid comparison predicate '" + args[1].Text + "'"});
      return result;
    }
    uint16_t predicate = static_cast<uint16_t>(*resolvedPredicate);
    semir::TypeId operandType = Module.Types.addInteger(64);
    if (args.size() > 3 && args[3].ValueKind == ProcValue::Kind::Value)
      operandType = Module.Values.get(valueArg(3)).Type;
    else if (args[2].ValueKind == ProcValue::Kind::Value)
      operandType = Module.Values.get(valueArg(2)).Type;
    semir::ValueId lhs = args[2].ValueKind == ProcValue::Kind::Value
                             ? valueArg(2)
                             : coerceValue(2, operandType);
    semir::ValueId rhs =
        args.size() > 3
            ? (args[3].ValueKind == ProcValue::Kind::Value
                   ? valueArg(3)
                   : coerceValue(3, lhs.isValid() ? Module.Values.get(lhs).Type
                                                  : operandType))
            : semir::ValueId();
    llvm::SmallVector<semir::ValueId, 2> operands{lhs};
    if (rhs.isValid())
      operands.push_back(rhs);
    uint16_t flags = args.size() > 4 ? trailingFlags(4) : 0;
    llvm::StringRef name = args.size() > (flags ? 5u : 4u)
                               ? trailingName(flags ? 5 : 4)
                               : llvm::StringRef();
    semir::TypeId resultType = Module.Types.addInteger(1);
    return emitProcInstruction(blockArg(0),
                               callee == "@pllvm.icmp" ? semir::Opcode::ICmp
                                                       : semir::Opcode::FCmp,
                               resultType, operands, location, flags, 0,
                               predicate, 0, 0, 0, 0, 0, 0, name);
  }

  if (callee == "@pllvm.select") {
    if (!require(4) || args[0].ValueKind != ProcValue::Kind::Block) {
      error(DiagnosticID::err_builder, location,
            {"select expects a block, condition, and two values"});
      return result;
    }
    semir::ValueId condition = valueArg(1);
    semir::ValueId trueValue = valueArg(2);
    semir::ValueId falseValue =
        args.size() > 3 ? valueArg(3) : semir::ValueId();
    llvm::SmallVector<semir::ValueId, 3> operands{condition, trueValue};
    if (falseValue.isValid())
      operands.push_back(falseValue);
    uint16_t flags = trailingFlags(4);
    return emitProcInstruction(blockArg(0), semir::Opcode::Select,
                               Module.Values.get(trueValue).Type, operands,
                               location, flags, 0, 0, 0, 0, 0, 0, 0, 0,
                               trailingName(flags ? 5 : 4));
  }

  if (callee == "@pllvm.phi") {
    if (!require(3) || args[0].ValueKind != ProcValue::Kind::Block ||
        args[1].ValueKind != ProcValue::Kind::Type) {
      error(DiagnosticID::err_builder, location,
            {"phi expects a block, type, and incoming pairs"});
      return result;
    }
    llvm::SmallVector<semir::ValueId, 4> operands;
    for (size_t index = 2; index + 1 < args.size(); index += 2) {
      operands.push_back(valueArg(index));
      operands.push_back(valueArg(index + 1));
    }
    return emitProcInstruction(blockArg(0), semir::Opcode::Phi, typeArg(1),
                               operands, location);
  }

  if (callee == "@pllvm.ret") {
    if (!require(1) || args[0].ValueKind != ProcValue::Kind::Block) {
      error(DiagnosticID::err_builder, location, {"ret expects a block"});
      return result;
    }
    llvm::SmallVector<semir::ValueId, 1> operands;
    if (args.size() > 1) {
      semir::TypeId returnType;
      semir::FunctionId parent = Module.Blocks.get(blockArg(0)).Parent;
      if (parent.isValid()) {
        semir::TypeId functionType =
            Module.Functions[parent.getRawEncoding()].Type;
        if (functionType.isValid() &&
            Module.Types.get(functionType).Kind == semir::TypeKind::Function)
          returnType = semir::TypeId(Module.Types.get(functionType).Data0);
      }
      semir::ValueId operand = coerceValue(1, returnType);
      if (operand.isValid())
        operands.push_back(operand);
    }
    return emitProcInstruction(blockArg(0), semir::Opcode::Ret, Module.VoidType,
                               operands, location);
  }

  if (callee == "@pllvm.br") {
    if (!require(2) || args[0].ValueKind != ProcValue::Kind::Block ||
        args[1].ValueKind != ProcValue::Kind::Block) {
      error(DiagnosticID::err_builder, location,
            {"br expects a block and a target block"});
      return result;
    }
    return emitProcInstruction(blockArg(0), semir::Opcode::Br, Module.VoidType,
                               {valueArg(1)}, location);
  }

  if (callee == "@pllvm.cond_br") {
    if (!require(4) || args[0].ValueKind != ProcValue::Kind::Block ||
        args[2].ValueKind != ProcValue::Kind::Block ||
        args[3].ValueKind != ProcValue::Kind::Block) {
      error(DiagnosticID::err_builder, location,
            {"cond_br expects a block, condition, and two target blocks"});
      return result;
    }
    semir::TypeId conditionType = Module.Types.addInteger(1);
    semir::ValueId condition = coerceValue(1, conditionType);
    if (!condition.isValid()) {
      error(DiagnosticID::err_builder, location,
            {"cond_br condition is not a value"});
      return result;
    }
    return emitProcInstruction(blockArg(0), semir::Opcode::Br, Module.VoidType,
                               {condition, valueArg(2), valueArg(3)}, location,
                               0, 0, 0, 1);
  }

  if (callee == "@pllvm.switch") {
    if (!require(3) || args[0].ValueKind != ProcValue::Kind::Block ||
        args[1].ValueKind != ProcValue::Kind::Value ||
        args[2].ValueKind != ProcValue::Kind::Block) {
      error(DiagnosticID::err_builder, location,
            {"switch expects a block, condition, default block, and cases"});
      return result;
    }
    semir::ValueId condition =
        args[1].ValueKind == ProcValue::Kind::Value
            ? valueArg(1)
            : coerceValue(
                  1, Module.Types.addInteger(args[1].Integer.getBitWidth()));
    llvm::SmallVector<semir::ValueId, 6> operands{condition, valueArg(2)};
    uint32_t caseCount = 0;
    for (size_t index = 3; index + 1 < args.size(); index += 2) {
      operands.push_back(valueArg(index));
      operands.push_back(valueArg(index + 1));
      ++caseCount;
    }
    return emitProcInstruction(blockArg(0), semir::Opcode::Switch,
                               Module.VoidType, operands, location, 0, 0, 0,
                               caseCount);
  }

  if (callee == "@pllvm.indirectbr") {
    if (!require(2) || args[0].ValueKind != ProcValue::Kind::Block ||
        args[1].ValueKind != ProcValue::Kind::Value) {
      error(DiagnosticID::err_builder, location,
            {"indirectbr expects a block, address, and targets"});
      return result;
    }
    llvm::SmallVector<semir::ValueId, 4> operands{valueArg(1)};
    for (size_t index = 2; index < args.size(); ++index)
      operands.push_back(valueArg(index));
    return emitProcInstruction(blockArg(0), semir::Opcode::IndirectBr,
                               Module.VoidType, operands, location);
  }

  if (callee == "@pllvm.unreachable") {
    if (!require(1) || args[0].ValueKind != ProcValue::Kind::Block)
      return result;
    return emitProcInstruction(blockArg(0), semir::Opcode::Unreachable,
                               Module.VoidType, {}, location);
  }

  if (callee == "@pllvm.alloca") {
    if (!require(2) || args[0].ValueKind != ProcValue::Kind::Block ||
        args[1].ValueKind != ProcValue::Kind::Type) {
      error(DiagnosticID::err_builder, location,
            {"alloca expects a block and an allocated type"});
      return result;
    }
    semir::TypeId allocated = typeArg(1);
    unsigned addressSpace =
        args.size() > 3 && args[3].ValueKind == ProcValue::Kind::Integer
            ? static_cast<unsigned>(procInt(args[3]))
            : 0;
    semir::TypeId pointerType = Module.Types.addPointer(addressSpace);
    llvm::SmallVector<semir::ValueId, 1> operands;
    if (args.size() > 2 && args[2].ValueKind == ProcValue::Kind::Value)
      operands.push_back(valueArg(2));
    uint16_t flags = args.size() > 4 ? trailingFlags(4) : 0;
    uint32_t alignment =
        args.size() > 5 ? static_cast<uint32_t>(procInt(args[5])) : 0;
    return emitProcInstruction(blockArg(0), semir::Opcode::Alloca, pointerType,
                               operands, location, flags, alignment, 0,
                               allocated.getRawEncoding());
  }

  if (callee == "@pllvm.load") {
    if (!require(3) || args[0].ValueKind != ProcValue::Kind::Block ||
        args[1].ValueKind != ProcValue::Kind::Type) {
      error(DiagnosticID::err_builder, location,
            {"load expects a block, loaded type, and pointer"});
      return result;
    }
    uint16_t flags = args.size() > 3 ? trailingFlags(3) : 0;
    uint32_t alignment =
        args.size() > 4 ? static_cast<uint32_t>(procInt(args[4])) : 0;
    uint16_t ordering =
        args.size() > 5 ? static_cast<uint16_t>(procInt(args[5])) : 7;
    uint32_t scope = args.size() > 6 ? static_cast<uint32_t>(procInt(args[6]))
                                     : semir::NameId::Invalid;
    semir::ValueId pointer = args[2].ValueKind == ProcValue::Kind::Value
                                 ? valueArg(2)
                                 : coerceValue(2, Module.Types.addPointer(0));
    return emitProcInstruction(blockArg(0), semir::Opcode::Load, typeArg(1),
                               {pointer}, location, flags, alignment, ordering,
                               0, scope);
  }

  if (callee == "@pllvm.store") {
    if (!require(3) || args[0].ValueKind != ProcValue::Kind::Block ||
        args[1].ValueKind != ProcValue::Kind::Value) {
      error(DiagnosticID::err_builder, location,
            {"store expects a block, value, and pointer"});
      return result;
    }
    uint16_t flags = args.size() > 3 ? trailingFlags(3) : 0;
    uint32_t alignment =
        args.size() > 4 ? static_cast<uint32_t>(procInt(args[4])) : 0;
    uint16_t ordering =
        args.size() > 5 ? static_cast<uint16_t>(procInt(args[5])) : 7;
    uint32_t scope = args.size() > 6 ? static_cast<uint32_t>(procInt(args[6]))
                                     : semir::NameId::Invalid;
    semir::ValueId pointer = args[2].ValueKind == ProcValue::Kind::Value
                                 ? valueArg(2)
                                 : coerceValue(2, Module.Types.addPointer(0));
    return emitProcInstruction(blockArg(0), semir::Opcode::Store,
                               Module.VoidType, {valueArg(1), pointer},
                               location, flags, alignment, ordering, 0, scope);
  }

  if (callee == "@pllvm.getelementptr" || callee == "@pllvm.gep") {
    if (!require(3) || args[0].ValueKind != ProcValue::Kind::Block ||
        args[1].ValueKind != ProcValue::Kind::Type ||
        args[2].ValueKind != ProcValue::Kind::Value) {
      error(DiagnosticID::err_builder, location,
            {"gep expects a block, source type, pointer, and indices"});
      return result;
    }
    llvm::SmallVector<semir::ValueId, 4> operands{valueArg(2)};
    size_t index = 3;
    for (; index < args.size(); ++index) {
      if (args[index].ValueKind != ProcValue::Kind::Value)
        break;
      operands.push_back(valueArg(index));
    }
    uint16_t flags = trailingFlags(index);
    if (flags)
      ++index;
    llvm::StringRef name = trailingName(index);
    semir::TypeId source = typeArg(1);
    semir::TypeId resultType = Module.Types.addPointer(0);
    return emitProcInstruction(blockArg(0), semir::Opcode::GetElementPtr,
                               resultType, operands, location, flags, 0, 0,
                               source.getRawEncoding(), 0, 0, 0, 0, 0, name);
  }

  {
    struct CastOperation {
      llvm::StringRef Name;
      semir::Opcode Op;
    };
    static const CastOperation casts[] = {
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
    for (const CastOperation &cast : casts) {
      if (callee != ("@pllvm." + cast.Name).str())
        continue;
      if (!require(3) || args[0].ValueKind != ProcValue::Kind::Block ||
          args[1].ValueKind != ProcValue::Kind::Value ||
          args[2].ValueKind != ProcValue::Kind::Type) {
        error(DiagnosticID::err_builder, location,
              {("'" + cast.Name + "' expects a block, value, and target type")
                   .str()});
        return result;
      }
      return emitProcInstruction(blockArg(0), cast.Op, typeArg(2),
                                 {valueArg(1)}, location, 0, 0, 0, 0, 0, 0, 0,
                                 0, 0, trailingName(3));
    }
  }

  if (callee == "@pllvm.call" || callee == "@pllvm.invoke" ||
      callee == "@pllvm.callbr") {
    if (!require(3) || args[0].ValueKind != ProcValue::Kind::Block ||
        args[1].ValueKind != ProcValue::Kind::Value ||
        args[2].ValueKind != ProcValue::Kind::Type) {
      error(DiagnosticID::err_builder, location,
            {"call expects a block, callee, and return type"});
      return result;
    }
    semir::ValueId calleeValue = valueArg(1);
    semir::TypeId returnType = typeArg(2);
    llvm::SmallVector<semir::ValueId, 4> operands{calleeValue};
    size_t index = 3;
    for (; index < args.size(); ++index) {
      if (args[index].ValueKind != ProcValue::Kind::Value)
        break;
      operands.push_back(valueArg(index));
    }
    uint32_t argumentCount = static_cast<uint32_t>(operands.size() - 1);
    llvm::SmallVector<semir::TypeId, 0> parameterTypes;
    for (size_t i = 1; i < operands.size(); ++i)
      parameterTypes.push_back(Module.Values.get(operands[i]).Type);
    semir::TypeId functionType =
        Module.Types.addFunction(returnType, parameterTypes, false);
    uint16_t flags = args.size() > index ? trailingFlags(index) : 0;
    if (flags)
      ++index;
    uint16_t callingConv =
        args.size() > index ? static_cast<uint16_t>(procInt(args[index])) : 0;
    if (args.size() > index &&
        args[index].ValueKind == ProcValue::Kind::Integer)
      ++index;
    llvm::StringRef name = trailingName(index);
    semir::Opcode opcode =
        callee == "@pllvm.call"
            ? semir::Opcode::Call
            : (callee == "@pllvm.invoke" ? semir::Opcode::Invoke
                                         : semir::Opcode::CallBr);
    if (opcode != semir::Opcode::Call) {
      // Invoke and callbr append destination blocks.
      while (index < args.size()) {
        if (args[index].ValueKind == ProcValue::Kind::Block)
          operands.push_back(valueArg(index));
        ++index;
      }
    }
    return emitProcInstruction(blockArg(0), opcode, returnType, operands,
                               location, flags, 0, 0,
                               functionType.getRawEncoding(), argumentCount, 0,
                               0, callingConv, 0, name);
  }

  if (callee == "@pllvm.freeze") {
    if (!require(2) || args[0].ValueKind != ProcValue::Kind::Block ||
        args[1].ValueKind != ProcValue::Kind::Value)
      return result;
    return emitProcInstruction(blockArg(0), semir::Opcode::Freeze,
                               Module.Values.get(valueArg(1)).Type,
                               {valueArg(1)}, location);
  }

  if (callee == "@pllvm.extractvalue" || callee == "@pllvm.insertvalue" ||
      callee == "@pllvm.extractelement" || callee == "@pllvm.insertelement" ||
      callee == "@pllvm.shufflevector") {
    bool insert =
        callee == "@pllvm.insertvalue" || callee == "@pllvm.insertelement";
    bool shuffle = callee == "@pllvm.shufflevector";
    size_t needed = shuffle ? 4 : (insert ? 3 : 2);
    if (!require(needed) || args[0].ValueKind != ProcValue::Kind::Block)
      return result;
    llvm::SmallVector<semir::ValueId, 4> operands;
    size_t index = 1;
    if (callee == "@pllvm.extractvalue" || callee == "@pllvm.insertvalue") {
      operands.push_back(valueArg(index++));
      if (insert)
        operands.push_back(valueArg(index++));
      llvm::SmallVector<unsigned, 0> indices;
      while (index < args.size() &&
             args[index].ValueKind == ProcValue::Kind::Integer) {
        indices.push_back(static_cast<unsigned>(procInt(args[index])));
        ++index;
      }
      semir::TypeId resultType = Module.Values.get(operands[0]).Type;
      if (callee == "@pllvm.extractvalue") {
        for (unsigned position : indices) {
          const semir::Type &type = Module.Types.get(resultType);
          if (type.Kind == semir::TypeKind::Struct) {
            llvm::ArrayRef<semir::TypeId> fields =
                Module.Types.getTypeList(type.Data0, type.Data1);
            if (position < fields.size())
              resultType = fields[position];
          } else if (type.Kind == semir::TypeKind::Array ||
                     type.Kind == semir::TypeKind::Vector) {
            resultType = semir::TypeId(type.Data0);
          }
        }
      } else {
        resultType = Module.Values.get(operands[0]).Type;
      }
      ProcValue emitted = emitProcInstruction(blockArg(0),
                                              callee == "@pllvm.extractvalue"
                                                  ? semir::Opcode::ExtractValue
                                                  : semir::Opcode::InsertValue,
                                              resultType, operands, location);
      if (emitted.ValueKind == ProcValue::Kind::Value && !indices.empty()) {
        semir::Value &value = Module.Values.get(
            semir::ValueId(static_cast<uint32_t>(emitted.ID)));
        if (value.Kind == semir::ValueKind::Instruction) {
          semir::InstId inst(value.Data);
          Module.Insts.setIndices(inst, indices);
          Module.Insts.getExtra(inst).Extra0 = indices[0];
        }
      }
      return emitted;
    }
    operands.push_back(valueArg(index++));
    if (shuffle) {
      operands.push_back(valueArg(index++));
      operands.push_back(valueArg(index++));
      semir::TypeId first = Module.Values.get(operands[0]).Type;
      semir::TypeId mask = Module.Values.get(operands[2]).Type;
      semir::TypeId element(Module.Types.get(first).Data0);
      semir::TypeId resultType =
          Module.Types.addVector(element, Module.Types.get(mask).Data1, false);
      return emitProcInstruction(blockArg(0), semir::Opcode::ShuffleVector,
                                 resultType, operands, location);
    }
    operands.push_back(valueArg(index++));
    if (insert)
      operands.push_back(valueArg(index++));
    semir::TypeId vectorType = Module.Values.get(operands[0]).Type;
    semir::TypeId resultType =
        insert ? vectorType
        : Module.Types.get(vectorType).Kind == semir::TypeKind::Vector
            ? semir::TypeId(Module.Types.get(vectorType).Data0)
            : vectorType;
    return emitProcInstruction(blockArg(0),
                               insert ? semir::Opcode::InsertElement
                                      : semir::Opcode::ExtractElement,
                               resultType, operands, location);
  }

  if (callee == "@pllvm.va_arg") {
    if (!require(2) || args[0].ValueKind != ProcValue::Kind::Block)
      return result;
    return emitProcInstruction(blockArg(0), semir::Opcode::VAArg, typeArg(2),
                               {valueArg(1)}, location);
  }

  if (callee == "@pllvm.resume") {
    if (!require(2) || args[0].ValueKind != ProcValue::Kind::Block)
      return result;
    return emitProcInstruction(blockArg(0), semir::Opcode::Resume,
                               Module.VoidType, {valueArg(1)}, location);
  }

  auto instructionValue = [&](semir::InstId instance) -> ProcValue {
    for (size_t i = 0; i != Module.Values.size(); ++i) {
      const semir::Value &value = Module.Values.get(semir::ValueId(i));
      if (value.Kind == semir::ValueKind::Instruction &&
          value.Data == instance.getRawEncoding()) {
        ProcValue result;
        result.ValueKind = ProcValue::Kind::Value;
        result.ID = i;
        return result;
      }
    }
    semir::ValueId value = Module.Values.add(semir::ValueKind::Instruction,
                                             Module.Insts.get(instance).Type,
                                             instance.getRawEncoding());
    ProcValue result;
    result.ValueKind = ProcValue::Kind::Value;
    result.ID = value.getRawEncoding();
    return result;
  };
  if (callee == "@pllvm.function_count" || callee == "@pllvm.global_count") {
    result.ValueKind = ProcValue::Kind::Integer;
    result.Integer = llvm::APInt(64, callee == "@pllvm.function_count"
                                         ? Module.Functions.size()
                                         : Module.Globals.size());
    return result;
  }
  if (callee == "@pllvm.module_function" || callee == "@pllvm.module_global") {
    if (!require(1))
      return result;
    uint64_t index = procInt(args[0]);
    if (callee == "@pllvm.module_function" && index < Module.Functions.size()) {
      result.ValueKind = ProcValue::Kind::Function;
      result.ID = index;
    } else if (callee == "@pllvm.module_global" &&
               index < Module.Globals.size()) {
      result.ValueKind = ProcValue::Kind::Global;
      result.ID = index;
    }
    return result;
  }
  if (callee == "@pllvm.function_name" || callee == "@pllvm.global_name") {
    if (!require(1))
      return result;
    if (callee == "@pllvm.function_name" &&
        args[0].ValueKind == ProcValue::Kind::Function) {
      result.ValueKind = ProcValue::Kind::String;
      result.Text = Module.Names.get(Module.Functions[args[0].ID].Name).str();
    } else if (callee == "@pllvm.global_name" &&
               args[0].ValueKind == ProcValue::Kind::Global) {
      result.ValueKind = ProcValue::Kind::String;
      result.Text = Module.Names.get(Module.Globals[args[0].ID].Name).str();
    }
    return result;
  }
  if (callee == "@pllvm.lookup_function" || callee == "@pllvm.lookup_global") {
    if (!require(1))
      return result;
    llvm::StringRef name = symbolText(0);
    if (callee == "@pllvm.lookup_function") {
      auto found = FunctionNames.find(name);
      if (found != FunctionNames.end()) {
        result.ValueKind = ProcValue::Kind::Function;
        result.ID = found->second.getRawEncoding();
      }
    } else {
      auto found = GlobalNames.find(name);
      if (found != GlobalNames.end()) {
        result.ValueKind = ProcValue::Kind::Global;
        result.ID = found->second.getRawEncoding();
      }
    }
    return result;
  }
  if (callee == "@pllvm.function_param_count" ||
      callee == "@pllvm.function_block_count" ||
      callee == "@pllvm.block_instruction_count" ||
      callee == "@pllvm.instruction_operand_count" ||
      callee == "@pllvm.value_use_count") {
    if (!require(1))
      return result;
    uint64_t count = 0;
    if (callee == "@pllvm.function_param_count" &&
        args[0].ValueKind == ProcValue::Kind::Function)
      count = Module.Functions[args[0].ID].Params.size();
    else if (callee == "@pllvm.function_block_count" &&
             args[0].ValueKind == ProcValue::Kind::Function)
      count = Module.Functions[args[0].ID].Blocks.size();
    else if (callee == "@pllvm.block_instruction_count" &&
             args[0].ValueKind == ProcValue::Kind::Block)
      count = Module.Blocks.get(semir::BlockId(args[0].ID)).Insts.size();
    else if (callee == "@pllvm.instruction_operand_count" &&
             args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &value = Module.Values.get(semir::ValueId(args[0].ID));
      if (value.Kind == semir::ValueKind::Instruction)
        count = Module.Insts.getOperandCount(semir::InstId(value.Data));
    } else if (callee == "@pllvm.value_use_count" &&
               args[0].ValueKind == ProcValue::Kind::Value) {
      semir::ValueId wanted(args[0].ID);
      for (size_t f = 0; f != Module.Functions.size(); ++f)
        for (semir::BlockId block : Module.Functions[f].Blocks)
          for (semir::InstId instance : Module.Blocks.get(block).Insts)
            for (semir::ValueId operand : Module.Insts.getOperands(instance))
              if (operand == wanted)
                ++count;
    }
    result.ValueKind = ProcValue::Kind::Integer;
    result.Integer = llvm::APInt(64, count);
    return result;
  }
  if (callee == "@pllvm.function_param" || callee == "@pllvm.function_block" ||
      callee == "@pllvm.block_instruction" ||
      callee == "@pllvm.instruction_operand" || callee == "@pllvm.value_use") {
    if (!require(2))
      return result;
    uint64_t index = procInt(args[1]);
    if (callee == "@pllvm.function_param" &&
        args[0].ValueKind == ProcValue::Kind::Function) {
      semir::Function &function = Module.Functions[args[0].ID];
      if (index < function.Params.size()) {
        result.ValueKind = ProcValue::Kind::Value;
        result.ID = function.Params[index].getRawEncoding();
      }
    } else if (callee == "@pllvm.function_block" &&
               args[0].ValueKind == ProcValue::Kind::Function) {
      semir::Function &function = Module.Functions[args[0].ID];
      if (index < function.Blocks.size()) {
        result.ValueKind = ProcValue::Kind::Block;
        result.ID = function.Blocks[index].getRawEncoding();
      }
    } else if (callee == "@pllvm.block_instruction" &&
               args[0].ValueKind == ProcValue::Kind::Block) {
      const semir::Block &block = Module.Blocks.get(semir::BlockId(args[0].ID));
      if (index < block.Insts.size())
        result = instructionValue(block.Insts[index]);
    } else if (callee == "@pllvm.instruction_operand" &&
               args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &value = Module.Values.get(semir::ValueId(args[0].ID));
      if (value.Kind == semir::ValueKind::Instruction) {
        auto operands = Module.Insts.getOperands(semir::InstId(value.Data));
        if (index < operands.size()) {
          result.ValueKind = ProcValue::Kind::Value;
          result.ID = operands[index].getRawEncoding();
        }
      }
    } else if (callee == "@pllvm.value_use" &&
               args[0].ValueKind == ProcValue::Kind::Value) {
      semir::ValueId wanted(args[0].ID);
      uint64_t seen = 0;
      bool found = false;
      for (size_t f = 0; f != Module.Functions.size() && !found; ++f)
        for (semir::BlockId block : Module.Functions[f].Blocks) {
          for (semir::InstId instance : Module.Blocks.get(block).Insts)
            for (semir::ValueId operand : Module.Insts.getOperands(instance)) {
              if (operand != wanted)
                continue;
              if (seen++ == index) {
                result = instructionValue(instance);
                found = true;
                break;
              }
            }
          if (found)
            break;
        }
    }
    return result;
  }
  if (callee == "@pllvm.instruction_opcode" ||
      callee == "@pllvm.instruction_flags") {
    if (!require(1) || args[0].ValueKind != ProcValue::Kind::Value)
      return result;
    const semir::Value &value = Module.Values.get(semir::ValueId(args[0].ID));
    if (value.Kind != semir::ValueKind::Instruction)
      return result;
    if (callee == "@pllvm.instruction_opcode") {
      result.ValueKind = ProcValue::Kind::Integer;
      result.Integer = llvm::APInt(
          64, static_cast<uint32_t>(
                  Module.Insts.get(semir::InstId(value.Data)).Kind));
    } else {
      result.ValueKind = ProcValue::Kind::Integer;
      result.Integer =
          llvm::APInt(64, Module.Insts.get(semir::InstId(value.Data)).Flags);
    }
    return result;
  }
  if (callee == "@pllvm.instruction_result_type") {
    if (!require(1) || args[0].ValueKind != ProcValue::Kind::Value)
      return result;
    const semir::Value &value = Module.Values.get(semir::ValueId(args[0].ID));
    if (value.Kind == semir::ValueKind::Instruction) {
      semir::TypeId type = Module.Insts.get(semir::InstId(value.Data)).Type;
      if (type.isValid())
        result = toHandle(type);
    }
    return result;
  }
  if (callee == "@pllvm.erase_instruction") {
    if (require(1) && args[0].ValueKind == ProcValue::Kind::Value) {
      const semir::Value &value = Module.Values.get(semir::ValueId(args[0].ID));
      if (value.Kind == semir::ValueKind::Instruction) {
        semir::InstId instance(value.Data);
        for (semir::Function &function : Module.Functions)
          for (semir::BlockId block : function.Blocks) {
            auto &instructions = Module.Blocks.get(block).Insts;
            llvm::erase_if(instructions, [&](semir::InstId candidate) {
              return candidate == instance;
            });
          }
      }
    }
    return result;
  }
  if (callee == "@pllvm.erase_block") {
    if (require(1) && args[0].ValueKind == ProcValue::Kind::Block) {
      semir::BlockId block(args[0].ID);
      semir::FunctionId parent = Module.Blocks.get(block).Parent;
      if (parent.isValid()) {
        auto &blocks = Module.Functions[parent.getRawEncoding()].Blocks;
        llvm::erase_if(blocks, [&](semir::BlockId candidate) {
          return candidate == block;
        });
      }
    }
    return result;
  }
  if (callee == "@pllvm.erase_global") {
    if (require(1) && args[0].ValueKind == ProcValue::Kind::Global) {
      uint32_t index = args[0].ID;
      if (index < Module.Globals.size()) {
        std::string name = Module.Names.get(Module.Globals[index].Name).str();
        GlobalNames.erase(name);
        Module.Globals[index].Name = semir::NameId();
        Module.Globals[index].IsDeclaration = true;
      }
    }
    return result;
  }
  if (callee == "@pllvm.erase_function") {
    if (require(1) && args[0].ValueKind == ProcValue::Kind::Function) {
      uint32_t index = args[0].ID;
      if (index < Module.Functions.size()) {
        std::string name = Module.Names.get(Module.Functions[index].Name).str();
        FunctionNames.erase(name);
        Module.Functions[index].Name = semir::NameId();
        Module.Functions[index].IsDeclaration = true;
      }
    }
    return result;
  }
  if (callee == "@pllvm.replace_all_uses") {
    if (!require(2) || args[0].ValueKind != ProcValue::Kind::Value ||
        args[1].ValueKind != ProcValue::Kind::Value)
      return result;
    semir::ValueId from(args[0].ID);
    semir::ValueId to(args[1].ID);
    for (size_t f = 0; f != Module.Functions.size(); ++f)
      for (semir::BlockId block : Module.Functions[f].Blocks)
        for (semir::InstId instance : Module.Blocks.get(block).Insts) {
          llvm::SmallVector<semir::ValueId, 4> operands(
              Module.Insts.getOperands(instance));
          bool changed = false;
          for (semir::ValueId &operand : operands)
            if (operand == from) {
              operand = to;
              changed = true;
            }
          if (changed)
            Module.Insts.setOperands(instance, operands);
        }
    return result;
  }
  if (callee == "@pllvm.void_type" || callee == "@pllvm.label_type" ||
      callee == "@pllvm.token_type" || callee == "@pllvm.metadata_type" ||
      callee == "@pllvm.x86_amx_type") {
    if (callee == "@pllvm.void_type")
      return toHandle(Module.VoidType);
    if (callee == "@pllvm.label_type")
      return toHandle(Module.LabelType);
    if (callee == "@pllvm.token_type")
      return toHandle(Module.TokenType);
    if (callee == "@pllvm.metadata_type")
      return toHandle(Module.MetadataType);
    return toHandle(Module.Types.addX86AMX());
  }
  if (callee == "@pllvm.byte_type") {
    if (!require(1))
      return result;
    return toHandle(
        Module.Types.addByte(static_cast<unsigned>(procInt(args[0]))));
  }
  if (callee == "@pllvm.target_ext_type") {
    if (!require(1))
      return result;
    llvm::SmallVector<semir::TypeId, 0> types;
    llvm::SmallVector<uint32_t, 0> integers;
    if (args.size() > 1 && args[1].ValueKind == ProcValue::Kind::List)
      for (uint64_t id : args[1].Elements)
        types.push_back(semir::TypeId(static_cast<uint32_t>(id)));
    if (args.size() > 2 && args[2].ValueKind == ProcValue::Kind::List)
      for (uint64_t id : args[2].Elements)
        integers.push_back(static_cast<uint32_t>(id));
    return toHandle(Module.Types.addTargetExt(Module.Names.add(symbolText(0)),
                                              types, integers));
  }
  if (callee == "@pllvm.struct_type" && args.size() > 2 &&
      args[2].ValueKind == ProcValue::Kind::String && !args[2].Text.empty()) {
    if (!require(3) || args[0].ValueKind != ProcValue::Kind::List ||
        args[1].ValueKind != ProcValue::Kind::Integer)
      return result;
    semir::NameId name = Module.Names.add(args[2].Text);
    semir::TypeId type = Module.Types.addNamedStruct(name);
    if (!Options.ModulePath.empty())
      Module.Types.setStructModule(type, Module.Names.add(Options.ModulePath));
    llvm::SmallVector<semir::TypeId, 0> fields;
    for (uint64_t id : args[0].Elements)
      fields.push_back(semir::TypeId(static_cast<uint32_t>(id)));
    Module.Types.setStructBody(type, fields, procInt(args[1]) != 0);
    return toHandle(type);
  }
  if (callee == "@pllvm.add_module_flag") {
    if (require(3) && args[0].ValueKind == ProcValue::Kind::Metadata &&
        args[2].ValueKind == ProcValue::Kind::Integer) {
      semir::Module::ModuleFlag flag;
      flag.Name = Module.Names.add(symbolText(1));
      flag.Behavior = static_cast<uint32_t>(procInt(args[2]));
      flag.Metadata = semir::MetadataId(static_cast<uint32_t>(args[0].ID));
      Module.ModuleFlags.push_back(flag);
    }
    return result;
  }
  if (callee == "@pllvm.metadata_kind" ||
      callee == "@pllvm.metadata_operand_count" ||
      callee == "@pllvm.metadata_operand" ||
      callee == "@pllvm.metadata_string_value" ||
      callee == "@pllvm.metadata_int_value") {
    if (!require(1) || args[0].ValueKind != ProcValue::Kind::Metadata)
      return result;
    const semir::Metadata &node = Module.Metadata.get(
        semir::MetadataId(static_cast<uint32_t>(args[0].ID)));
    if (callee == "@pllvm.metadata_kind") {
      result.ValueKind = ProcValue::Kind::Integer;
      result.Integer = llvm::APInt(64, static_cast<uint32_t>(node.Kind));
    } else if (callee == "@pllvm.metadata_operand_count") {
      result.ValueKind = ProcValue::Kind::Integer;
      result.Integer = llvm::APInt(64, node.Operands.size());
    } else if (callee == "@pllvm.metadata_operand") {
      if (require(2) && procInt(args[1]) < node.Operands.size()) {
        result.ValueKind = ProcValue::Kind::Metadata;
        result.ID = node.Operands[procInt(args[1])].getRawEncoding();
      }
    } else if (callee == "@pllvm.metadata_string_value") {
      result.ValueKind = ProcValue::Kind::String;
      result.Text = Module.Names.get(node.Name).str();
    } else {
      result.ValueKind = ProcValue::Kind::Integer;
      result.Integer = llvm::APInt(64, node.IntValue);
    }
    return result;
  }
  if (callee == "@pllvm.metadata_int_width") {
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Integer;
    node.Data0 = args.empty() ? 32 : static_cast<uint32_t>(procInt(args[0]));
    node.IntValue = args.size() > 1 ? procInt(args[1]) : 0;
    result.ValueKind = ProcValue::Kind::Metadata;
    result.ID = Module.Metadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.metadata_distinct_node") {
    semir::Metadata node;
    node.Kind = semir::MetadataKind::DistinctNode;
    if (!args.empty() && args[0].ValueKind == ProcValue::Kind::List)
      for (uint64_t id : args[0].Elements)
        node.Operands.push_back(semir::MetadataId(static_cast<uint32_t>(id)));
    result.ValueKind = ProcValue::Kind::Metadata;
    result.ID = Module.Metadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.metadata_float") {
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Float;
    node.Data0 = static_cast<uint32_t>(semir::FloatKind::Double);
    if (!args.empty() && args[0].ValueKind == ProcValue::Kind::Float)
      node.IntValue = args[0].Float.bitcastToAPInt().getZExtValue();
    result.ValueKind = ProcValue::Kind::Metadata;
    result.ID = Module.Metadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.metadata_null") {
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Null;
    result.ValueKind = ProcValue::Kind::Metadata;
    result.ID = Module.Metadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.metadata_global") {
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Global;
    node.Name = Module.Names.add(symbolText(0));
    result.ValueKind = ProcValue::Kind::Metadata;
    result.ID = Module.Metadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.named_metadata") {
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Named;
    node.Name = Module.Names.add(symbolText(0));
    if (args.size() > 1 && args[1].ValueKind == ProcValue::Kind::List)
      for (uint64_t id : args[1].Elements)
        node.Operands.push_back(semir::MetadataId(static_cast<uint32_t>(id)));
    result.ValueKind = ProcValue::Kind::Metadata;
    result.ID = Module.Metadata.add(std::move(node)).getRawEncoding();
    return result;
  }
  if (callee == "@pllvm.instruction") {
    if (!require(4) || args[1].ValueKind != ProcValue::Kind::Block ||
        args[3].ValueKind != ProcValue::Kind::Type) {
      error(
          DiagnosticID::err_builder, location,
          {"instruction expects an opcode, block, operands, and result type"});
      return result;
    }
    semir::Opcode opcode = parseOpcode(args[0].Text);
    if (opcode == semir::Opcode::Unreachable && args[0].Text != "unreachable") {
      error(DiagnosticID::err_builder, location,
            {"unknown opcode '" + args[0].Text + "'"});
      return result;
    }
    llvm::SmallVector<semir::ValueId, 4> operands;
    if (args[2].ValueKind == ProcValue::Kind::List)
      for (uint64_t id : args[2].Elements)
        operands.push_back(semir::ValueId(static_cast<uint32_t>(id)));
    llvm::SmallVector<unsigned, 0> indices;
    if (args.size() > 4 && args[4].ValueKind == ProcValue::Kind::List)
      for (uint64_t id : args[4].Elements)
        indices.push_back(static_cast<unsigned>(id));
    uint16_t flags =
        args.size() > 5 ? static_cast<uint16_t>(procInt(args[5])) : 0;
    uint16_t predicate =
        args.size() > 6 ? static_cast<uint16_t>(procInt(args[6])) : 0;
    uint32_t alignment =
        args.size() > 7 ? static_cast<uint32_t>(procInt(args[7])) : 0;
    uint32_t extra0 =
        args.size() > 8 ? static_cast<uint32_t>(procInt(args[8])) : 0;
    uint32_t extra1 =
        args.size() > 9 ? static_cast<uint32_t>(procInt(args[9])) : 0;
    uint32_t extra2 =
        args.size() > 10 ? static_cast<uint32_t>(procInt(args[10])) : 0;
    llvm::StringRef name = args.size() > 11 ? stringArg(11) : llvm::StringRef();
    uint16_t fastMath =
        args.size() > 12 ? static_cast<uint16_t>(procInt(args[12])) : 0;
    ProcValue emitted = emitProcInstruction(
        blockArg(1), opcode, typeArg(3), operands, location, flags, alignment,
        predicate, extra0, extra1, extra2, 0, 0, fastMath, name);
    if (emitted.ValueKind == ProcValue::Kind::Value && !indices.empty()) {
      semir::Value &value =
          Module.Values.get(semir::ValueId(static_cast<uint32_t>(emitted.ID)));
      if (value.Kind == semir::ValueKind::Instruction) {
        semir::InstId inst(value.Data);
        Module.Insts.setIndices(inst, indices);
        Module.Insts.getExtra(inst).Extra0 = indices.empty() ? 0 : indices[0];
      }
    }
    return emitted;
  }

  error(DiagnosticID::err_builder, location,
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
  auto parsedParameters = meta::parseParameters(
      *definition.Tokens, definition.ParamsBegin, definition.ParamsEnd, false);
  if (!parsedParameters) {
    error(DiagnosticID::err_macro_invalid, location,
          {llvm::toString(parsedParameters.takeError())});
    return;
  }
  const llvm::SmallVector<meta::Parameter, 0> &parameters = *parsedParameters;
  if (!invocation.consume(TokenKind::LParen)) {
    error(DiagnosticID::err_macro_invalid, location,
          {"expected '(' after proc macro name"});
    return;
  }
  llvm::SmallVector<meta::Value, 4> arguments;
  size_t parameterIndex = 0;
  while (!invocation.atEnd() && !invocation.at(TokenKind::RParen)) {
    if (parameterIndex >= parameters.size()) {
      error(DiagnosticID::err_macro_invalid, location,
            {"proc macro argument count mismatch"});
      return;
    }
    const meta::Parameter &parameter = parameters[parameterIndex++];
    switch (parameter.ParamKind) {
    case meta::Parameter::Kind::Type: {
      invocation.consumeKeyword("type");
      TokenIndex begin = invocation.getIndex();
      semir::TypeId type = parseType(invocation);
      TokenIndex end = invocation.previousIndex();
      arguments.push_back(procSpanValue(meta::ValueKind::Type,
                                        type.getRawEncoding(), begin, end));
      break;
    }
    case meta::Parameter::Kind::Symbol: {
      invocation.consumeKeyword("symbol");
      meta::Value value;
      value.Kind = meta::ValueKind::Symbol;
      if (invocation.at(TokenKind::GlobalName) ||
          invocation.at(TokenKind::LocalName)) {
        value.Text = stripSigil(invocation.spelling());
        invocation.advance();
      } else {
        error(DiagnosticID::err_macro_invalid, invocation.getIndex(),
              {"proc macro argument expects a symbol"});
      }
      arguments.push_back(std::move(value));
      break;
    }
    case meta::Parameter::Kind::Integer: {
      invocation.consumeKeyword("value");
      if (invocation.at(TokenKind::Identifier) &&
          isTypeKeyword(invocation.spelling()))
        (void)parseType(invocation);
      bool negative = false;
      if (invocation.at(TokenKind::Minus)) {
        negative = true;
        invocation.advance();
      }
      if (!invocation.at(TokenKind::Integer)) {
        error(DiagnosticID::err_macro_invalid, invocation.getIndex(),
              {"proc macro argument expects an integer"});
        break;
      }
      llvm::StringRef text = invocation.spelling();
      unsigned radix = 10;
      if (text.starts_with("0x") || text.starts_with("0X")) {
        text = text.drop_front(2);
        radix = 16;
      }
      unsigned bits = parameter.Bits ? parameter.Bits : 64;
      llvm::APInt value(bits, text, radix);
      if (negative)
        value = -value;
      invocation.advance();
      arguments.push_back(meta::Value::integer(std::move(value)));
      break;
    }
    case meta::Parameter::Kind::Float: {
      invocation.consumeKeyword("value");
      if (invocation.at(TokenKind::Identifier) &&
          isTypeKeyword(invocation.spelling()))
        (void)parseType(invocation);
      bool negative = false;
      if (invocation.at(TokenKind::Minus)) {
        negative = true;
        invocation.advance();
      }
      if (!invocation.at(TokenKind::Float) &&
          !invocation.at(TokenKind::Integer)) {
        error(DiagnosticID::err_macro_invalid, invocation.getIndex(),
              {"proc macro argument expects a floating-point value"});
        break;
      }
      llvm::APFloat value(llvm::APFloat::IEEEdouble());
      auto status = value.convertFromString(invocation.spelling(),
                                            llvm::APFloat::rmNearestTiesToEven);
      if (!status) {
        llvm::consumeError(status.takeError());
        error(DiagnosticID::err_macro_invalid, invocation.getIndex(),
              {"invalid floating-point proc macro argument"});
        break;
      }
      if (negative)
        value.changeSign();
      invocation.advance();
      arguments.push_back(meta::Value::floating(std::move(value)));
      break;
    }
    case meta::Parameter::Kind::Code: {
      invocation.consumeKeyword("code");
      if (!invocation.at(TokenKind::LBrace)) {
        error(DiagnosticID::err_macro_invalid, invocation.getIndex(),
              {"proc macro argument expects a code block"});
        break;
      }
      uint32_t open = invocation.getIndex().getRawEncoding();
      unsigned depth = 0;
      uint32_t close = open;
      for (; close < definition.Tokens->size(); ++close) {
        TokenKind kind = this->syntax().Tokens.getToken(TokenIndex(close)).Kind;
        if (kind == TokenKind::LBrace)
          ++depth;
        else if (kind == TokenKind::RBrace && --depth == 0)
          break;
      }
      TokenIndex begin(open + 1);
      TokenIndex end(close == open ? open : close - 1);
      auto fragment = std::make_shared<meta::CodeFragment>();
      for (uint32_t i = begin.getRawEncoding();
           i <= end.getRawEncoding() && i < this->syntax().Tokens.size(); ++i) {
        meta::CodeFragment::Piece piece;
        piece.Tok = this->syntax().Tokens.getToken(TokenIndex(i));
        piece.Spelling = this->syntax().Tokens.getSpelling(TokenIndex(i)).str();
        piece.Line = this->syntax().Tokens.getLine(TokenIndex(i));
        fragment->Pieces.push_back(std::move(piece));
      }
      while (!invocation.atEnd() &&
             invocation.getIndex().getRawEncoding() <= close)
        invocation.advance();
      arguments.push_back(meta::Value::code(std::move(fragment)));
      break;
    }
    case meta::Parameter::Kind::String: {
      invocation.consumeKeyword("value");
      if (invocation.at(TokenKind::String) ||
          invocation.at(TokenKind::CString)) {
        arguments.push_back(meta::Value::text(meta::ValueKind::String,
                                              unquote(invocation.spelling())));
        invocation.advance();
      } else {
        error(DiagnosticID::err_macro_invalid, invocation.getIndex(),
              {"proc macro argument expects a string"});
      }
      break;
    }
    case meta::Parameter::Kind::Value:
    case meta::Parameter::Kind::Handle:
    case meta::Parameter::Kind::List:
    case meta::Parameter::Kind::SSAContainer: {
      invocation.consumeKeyword("value");
      arguments.push_back(toMetaValue(evalProcArg(invocation)));
      break;
    }
    }
    if (!invocation.consume(TokenKind::Comma))
      break;
  }
  invocation.consume(TokenKind::RParen);
  if (parameterIndex != parameters.size()) {
    error(DiagnosticID::err_macro_invalid, location,
          {"proc macro argument count mismatch"});
    return;
  }

  meta::FunctionDefinition function;
  function.Name = name.str();
  function.Tokens = definition.Tokens;
  function.Parameters = parameters;
  function.BodyOpen = definition.BodyOpen;
  function.BodyClose = definition.BodyClose;
  function.ReturnKind = meta::ValueKind::Void;

  RanProcMacro = true;
  LastProcMacroLocation = location;
  semir::BlockId savedBlock = ActiveProcBlock;
  TokenIndex savedInvocation = ActiveProcInvocation;
  ActiveProcBlock = currentBlock;
  ActiveProcInvocation = location;
  CompileTimeRuntime runtime(*this, true);
  meta::Engine engine(runtime, Diagnostics);
  auto result = engine.execute(function, arguments);
  ActiveProcBlock = savedBlock;
  ActiveProcInvocation = savedInvocation;
  if (!result) {
    error(DiagnosticID::err_macro_invalid, location,
          {llvm::toString(result.takeError())});
    return;
  }
}

void Sema::Impl::parseMetaFunction(NodeId node) {
  Cursor cursor(this->syntax().Tokens, this->syntax().Tree.getTokenIndex(node),
                this->syntax().Tree.getEndTokenIndex(node));
  if (!cursor.consumeKeyword("meta") || !cursor.consumeKeyword("define"))
    return;
  semir::TypeId returnType;
  if (cursor.at(TokenKind::Identifier) &&
      (cursor.spelling() == "code" || cursor.spelling() == "type" ||
       cursor.spelling() == "symbol" || cursor.spelling() == "module" ||
       cursor.spelling() == "value"))
    cursor.advance();
  else
    returnType = parseType(cursor);
  while (!cursor.atEnd() && !cursor.at(TokenKind::GlobalName))
    cursor.advance();
  if (!cursor.at(TokenKind::GlobalName))
    return;
  (void)returnType;
  MetaFunctionDef definition;
  definition.Name = stripSigil(cursor.spelling());
  definition.Begin = this->syntax().Tree.getTokenIndex(node);
  definition.End = this->syntax().Tree.getEndTokenIndex(node);
  TokenIndex nameIndex = cursor.getIndex();
  if (llvm::StringRef(definition.Name).starts_with("_pllvm_"))
    error(DiagnosticID::err_reserved_symbol, nameIndex, {definition.Name});
  definition.Tokens = &this->syntax().Tokens;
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
  definition.BodyClose = this->syntax().Tree.getEndTokenIndex(node);
  auto existing = MetaFunctions.find(definition.Name);
  if (existing != MetaFunctions.end() &&
      existing->second.Tokens == &this->syntax().Tokens) {
    error(DiagnosticID::err_duplicate_definition, nameIndex, {definition.Name});
    return;
  }
  MetaFunctions[definition.Name] = std::move(definition);
}

void Sema::Impl::prepareMetaFunctions() {
  for (NodeId item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(item) != NodeKind::MetaDefine)
      continue;
    if (!isEnabled(item))
      continue;
    parseMetaFunction(item);
  }
}

void Sema::Impl::importMetaDefinitions() {
  for (ImportedModule &import : Options.ImportedModules) {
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
      if (import.Selected.empty())
        import.ExposedNames.push_back(localName.str());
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
      if (import.Selected.empty())
        import.ExposedNames.push_back(localName.str());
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
    if (import.Module) {
      for (const semir::MetaItem &item : import.Module->MetaItems) {
        if (item.Kind == semir::MetaItemKind::Macro && import.Selected.empty())
          import.ExposedNames.push_back(
              import.Module->Names.get(item.Name).str());
        if (item.Kind != semir::MetaItemKind::Template || item.Text.empty())
          continue;
        FileID file = SourceManagerRef.addBuffer(
            ("<interface>." + import.Module->ModulePath + "." +
             import.Module->Names.get(item.Name))
                .str(),
            item.Text);
        TokenizedBuffer tokens =
            Lexer::tokenize(SourceManagerRef, file, Diagnostics);
        auto parsed = std::make_unique<ParsedFile>(Parser::parseTokens(
            SourceManagerRef, std::move(tokens), Diagnostics));
        NodeId templateNode;
        for (NodeId node : parsed->Items)
          if (parsed->Tree.getNodeKind(node) == NodeKind::MetaTemplate) {
            templateNode = node;
            break;
          }
        if (!templateNode.isValid())
          continue;
        llvm::StringMap<semir::MetadataId> savedMetadataDefs;
        savedMetadataDefs.swap(MetadataDefs);
        ParsedFile *metadataFile = parsed.get();
        ParsedFile *savedMetadataFile = ActiveFile;
        ActiveFile = metadataFile;
        prepareMetadata();
        ActiveFile = savedMetadataFile;
        llvm::StringMap<semir::MetadataId> templateMetadata;
        templateMetadata.swap(MetadataDefs);
        MetadataDefs.swap(savedMetadataDefs);
        llvm::StringMap<TemplateDef> savedTemplates;
        savedTemplates.swap(Templates);
        ParsedFile *savedFile = ActiveFile;
        ActiveFile = parsed.get();
        parseTemplateDefinition(templateNode);
        ActiveFile = savedFile;
        if (Templates.empty()) {
          Templates.swap(savedTemplates);
          continue;
        }
        TemplateDef definition = std::move(Templates.begin()->second);
        llvm::StringRef sourceName = Templates.begin()->getKey();
        Templates.swap(savedTemplates);
        if (item.HasFastMathDefaults) {
          definition.HasFastMathDefaults = true;
          definition.FastMathFlags |= item.FastMathFlags;
        }
        definition.File = parsed.get();
        definition.DefiningModule = import.Module->ModulePath;
        definition.SourceModule = import.Module;
        definition.MetadataDefs = std::move(templateMetadata);
        definition.Imported = true;
        ImportedFiles.push_back(std::move(parsed));
        auto insertTemplate = [&](llvm::StringRef name) {
          if (name.empty())
            return;
          auto existing = Templates.find(name);
          if (existing != Templates.end()) {
            if (existing->second.Imported &&
                existing->second.DefiningModule == definition.DefiningModule &&
                existing->second.Name == definition.Name)
              return;
            llvm::SmallVector<std::string, 1> args{name.str()};
            Diagnostics.report(DiagnosticID::err_import_collision,
                               import.Location, args);
            return;
          }
          Templates.try_emplace(name, definition);
        };
        insertTemplate(exposedName(sourceName));
        if (!import.Path.empty())
          insertTemplate(import.Path + "." + sourceName.str());
        if (!import.Alias.empty())
          insertTemplate(import.Alias + "." + sourceName.str());
      }
    }
  }
}

std::optional<llvm::APInt> Sema::Impl::evaluateMetaFunctionJIT(
    const MetaFunctionDef &definition, llvm::ArrayRef<llvm::APInt> arguments,
    meta::ValueKind returnKind, unsigned returnBits) {
  if (returnKind != meta::ValueKind::Integer)
    return std::nullopt;
  auto jitOrErr = meta::JIT::create();
  if (!jitOrErr) {
    llvm::consumeError(jitOrErr.takeError());
    return std::nullopt;
  }
  std::unique_ptr<meta::JIT> jit = std::move(*jitOrErr);
  builder::Builder builder(jit->getContext(), "pllvm-meta");
  builder::Handle i64 = builder.integerType(64);
  if (i64 == builder::InvalidHandle)
    return std::nullopt;

  llvm::StringMap<builder::Handle> functionHandles;
  llvm::StringSet<> compiling;

  std::function<builder::Handle(const MetaFunctionDef &)> compileFunction;
  compileFunction = [&](const MetaFunctionDef &def) -> builder::Handle {
    auto existing = functionHandles.find(def.Name);
    if (existing != functionHandles.end())
      return existing->second;
    if (!compiling.insert(def.Name).second)
      return builder::InvalidHandle;
    auto parameters = meta::parseParameters(*def.Tokens, def.ParamsBegin,
                                            def.ParamsEnd, false);
    if (!parameters) {
      compiling.erase(def.Name);
      return builder::InvalidHandle;
    }
    llvm::SmallVector<builder::Handle, 4> parameterTypes(parameters->size(),
                                                         i64);
    builder::Handle functionType = builder.functionType(i64, parameterTypes);
    builder::Handle function = builder.function(functionType, def.Name);
    if (functionType == builder::InvalidHandle ||
        function == builder::InvalidHandle) {
      compiling.erase(def.Name);
      return builder::InvalidHandle;
    }
    functionHandles[def.Name] = function;
    builder::Handle entry = builder.block(function, "entry");
    if (entry == builder::InvalidHandle) {
      compiling.erase(def.Name);
      return builder::InvalidHandle;
    }

    llvm::StringMap<builder::Handle> values;
    for (size_t i = 0; i != parameters->size(); ++i) {
      builder::Handle parameter =
          builder.parameter(entry, i64, (*parameters)[i].Name);
      if (parameter == builder::InvalidHandle) {
        compiling.erase(def.Name);
        return builder::InvalidHandle;
      }
      values[(*parameters)[i].Name] = parameter;
    }

    llvm::StringMap<builder::Handle> blocks;
    blocks["entry"] = entry;
    {
      Cursor scan(*def.Tokens, TokenIndex(def.BodyOpen.getRawEncoding() + 1),
                  def.BodyClose);
      while (!scan.atEnd()) {
        if (scan.at(TokenKind::Identifier) &&
            scan.peek(1).Kind == TokenKind::Colon) {
          std::string label = scan.spelling().str();
          scan.advance(2);
          if (!blocks.count(label)) {
            builder::Handle labelBlock = builder.block(function, label);
            if (labelBlock == builder::InvalidHandle) {
              compiling.erase(def.Name);
              return builder::InvalidHandle;
            }
            blocks[label] = labelBlock;
          }
          continue;
        }
        scan.advance();
      }
    }

    builder::Handle current = entry;
    std::function<builder::Handle(Cursor &)> parseTypeHandle;
    parseTypeHandle = [&](Cursor &cursor) -> builder::Handle {
      if (cursor.consume(TokenKind::LBrace)) {
        llvm::SmallVector<builder::Handle, 4> fields;
        while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
          builder::Handle field = parseTypeHandle(cursor);
          if (field == builder::InvalidHandle)
            return builder::InvalidHandle;
          fields.push_back(field);
          if (!cursor.consume(TokenKind::Comma))
            break;
        }
        if (!cursor.consume(TokenKind::RBrace))
          return builder::InvalidHandle;
        return builder.structType(fields, false);
      }
      if (cursor.consume(TokenKind::LBracket)) {
        uint64_t count = 0;
        if (cursor.at(TokenKind::Integer)) {
          if (cursor.spelling().getAsInteger(10, count))
            return builder::InvalidHandle;
          cursor.advance();
        }
        if (!cursor.consumeKeyword("x"))
          return builder::InvalidHandle;
        builder::Handle element = parseTypeHandle(cursor);
        if (element == builder::InvalidHandle)
          return builder::InvalidHandle;
        if (!cursor.consume(TokenKind::RBracket))
          return builder::InvalidHandle;
        return builder.arrayType(element, count);
      }
      if (!cursor.at(TokenKind::Identifier))
        return builder::InvalidHandle;
      llvm::StringRef spelling = cursor.spelling();
      cursor.advance();
      if (spelling == "float")
        return builder.floatType(2);
      if (spelling == "double")
        return builder.floatType(3);
      if (spelling == "half")
        return builder.floatType(0);
      if (spelling == "bfloat")
        return builder.floatType(1);
      if (spelling == "x86_fp80")
        return builder.floatType(4);
      if (spelling == "fp128")
        return builder.floatType(5);
      if (spelling == "ppc_fp128")
        return builder.floatType(6);
      if (spelling == "ptr")
        return builder.pointerType();
      if (spelling.starts_with("i") && spelling.size() > 1) {
        unsigned bits = 0;
        if (!spelling.drop_front().getAsInteger(10, bits))
          return builder.integerType(bits);
      }
      return builder::InvalidHandle;
    };
    auto operand = [&](Cursor &cursor) -> std::optional<builder::Handle> {
      bool negative = cursor.at(TokenKind::Minus);
      if (negative)
        cursor.advance();
      if (cursor.at(TokenKind::LocalName) || cursor.at(TokenKind::MetaName)) {
        std::string name = stripSigil(cursor.spelling());
        cursor.advance();
        auto it = values.find(name);
        if (it == values.end())
          return builder::InvalidHandle;
        return it->second;
      }
      if (cursor.at(TokenKind::Integer)) {
        llvm::StringRef text = cursor.spelling();
        cursor.advance();
        uint64_t value = 0;
        if (text.getAsInteger(10, value))
          return builder::InvalidHandle;
        llvm::APInt constantValue(64, value);
        if (negative)
          constantValue = -constantValue;
        builder::Handle constant = builder.constantInteger(i64, constantValue);
        return constant == builder::InvalidHandle
                   ? std::nullopt
                   : std::optional<builder::Handle>(constant);
      }
      return builder::InvalidHandle;
    };

    Cursor body(*def.Tokens, TokenIndex(def.BodyOpen.getRawEncoding() + 1),
                def.BodyClose);
    bool sawReturn = false;
    while (!body.atEnd()) {
      if (body.at(TokenKind::LocalName) &&
          body.peek(1).Kind == TokenKind::Equal) {
        std::string result = stripSigil(body.spelling());
        uint32_t line = def.Tokens->getLine(body.getIndex());
        body.advance(2);
        std::string opcode = body.spelling().str();
        body.advance();
        builder::Handle value = builder::InvalidHandle;
        if (opcode == "alloca") {
          while (!body.atEnd() && body.at(TokenKind::Identifier) &&
                 isTypeKeyword(body.spelling()))
            body.advance();
          value = builder.createAlloca(current, i64);
        } else if (opcode == "load") {
          while (!body.atEnd() && body.at(TokenKind::Identifier) &&
                 isTypeKeyword(body.spelling()))
            body.advance();
          body.consumeKeyword("ptr");
          auto pointer = operand(body);
          if (!pointer)
            return builder::InvalidHandle;
          value = builder.load(current, i64, *pointer, 0, false);
        } else if (opcode == "icmp") {
          std::string predicate = body.spelling().str();
          body.advance();
          while (!body.atEnd() && body.at(TokenKind::Identifier) &&
                 isTypeKeyword(body.spelling()))
            body.advance();
          auto lhs = operand(body);
          if (!lhs || !body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          auto rhs = operand(body);
          if (!rhs)
            return builder::InvalidHandle;
          unsigned predicateValue = 0;
          if (predicate == "eq")
            predicateValue = llvm::CmpInst::ICMP_EQ;
          else if (predicate == "ne")
            predicateValue = llvm::CmpInst::ICMP_NE;
          else if (predicate == "slt")
            predicateValue = llvm::CmpInst::ICMP_SLT;
          else if (predicate == "sle")
            predicateValue = llvm::CmpInst::ICMP_SLE;
          else if (predicate == "sgt")
            predicateValue = llvm::CmpInst::ICMP_SGT;
          else if (predicate == "sge")
            predicateValue = llvm::CmpInst::ICMP_SGE;
          else if (predicate == "ult")
            predicateValue = llvm::CmpInst::ICMP_ULT;
          else if (predicate == "ule")
            predicateValue = llvm::CmpInst::ICMP_ULE;
          else if (predicate == "ugt")
            predicateValue = llvm::CmpInst::ICMP_UGT;
          else if (predicate == "uge")
            predicateValue = llvm::CmpInst::ICMP_UGE;
          else
            return builder::InvalidHandle;
          value = builder.icmp(predicateValue, current, *lhs, *rhs);
        } else if (opcode == "select") {
          auto condition = operand(body);
          if (!condition || !body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          auto trueValue = operand(body);
          if (!trueValue || !body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          auto falseValue = operand(body);
          if (!falseValue)
            return builder::InvalidHandle;
          value = builder.select(current, *condition, *trueValue, *falseValue);
        } else if (opcode == "insertvalue") {
          builder::Handle aggregateType = parseTypeHandle(body);
          if (aggregateType == builder::InvalidHandle)
            return builder::InvalidHandle;
          builder::Handle aggregate;
          if (body.atKeyword("zeroinitializer")) {
            body.advance();
            aggregate = builder.constantZero(aggregateType);
          } else if (body.atKeyword("undef")) {
            body.advance();
            aggregate = builder.undef(aggregateType);
          } else {
            auto found = operand(body);
            if (!found)
              return builder::InvalidHandle;
            aggregate = *found;
          }
          if (!body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          builder::Handle elementType = parseTypeHandle(body);
          if (elementType == builder::InvalidHandle)
            return builder::InvalidHandle;
          auto element = operand(body);
          if (!element || !body.consume(TokenKind::Comma) ||
              !body.at(TokenKind::Integer))
            return builder::InvalidHandle;
          uint64_t index = 0;
          if (body.spelling().getAsInteger(10, index))
            return builder::InvalidHandle;
          body.advance();
          value = builder.insertValue(current, aggregate, *element,
                                      static_cast<unsigned>(index));
        } else if (opcode == "extractvalue") {
          builder::Handle aggregateType = parseTypeHandle(body);
          if (aggregateType == builder::InvalidHandle)
            return builder::InvalidHandle;
          auto aggregate = operand(body);
          if (!aggregate || !body.consume(TokenKind::Comma) ||
              !body.at(TokenKind::Integer))
            return builder::InvalidHandle;
          uint64_t index = 0;
          if (body.spelling().getAsInteger(10, index))
            return builder::InvalidHandle;
          body.advance();
          value = builder.extractValue(current, *aggregate,
                                       static_cast<unsigned>(index));
        } else if (opcode == "fadd" || opcode == "fsub" || opcode == "fmul" ||
                   opcode == "fdiv" || opcode == "frem") {
          builder::Handle type = parseTypeHandle(body);
          if (type == builder::InvalidHandle)
            return builder::InvalidHandle;
          auto lhs = operand(body);
          if (!lhs || !body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          auto rhs = operand(body);
          if (!rhs)
            return builder::InvalidHandle;
          unsigned instructionOpcode = llvm::Instruction::FAdd;
          if (opcode == "fsub")
            instructionOpcode = llvm::Instruction::FSub;
          else if (opcode == "fmul")
            instructionOpcode = llvm::Instruction::FMul;
          else if (opcode == "fdiv")
            instructionOpcode = llvm::Instruction::FDiv;
          else if (opcode == "frem")
            instructionOpcode = llvm::Instruction::FRem;
          value = builder.instruction(instructionOpcode, current, {*lhs, *rhs},
                                      type);
        } else if (opcode == "fcmp") {
          std::string predicate = body.spelling().str();
          body.advance();
          builder::Handle type = parseTypeHandle(body);
          if (type == builder::InvalidHandle)
            return builder::InvalidHandle;
          auto lhs = operand(body);
          if (!lhs || !body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          auto rhs = operand(body);
          if (!rhs)
            return builder::InvalidHandle;
          unsigned predicateValue = 0;
          if (predicate == "oeq")
            predicateValue = llvm::CmpInst::FCMP_OEQ;
          else if (predicate == "one")
            predicateValue = llvm::CmpInst::FCMP_ONE;
          else if (predicate == "olt")
            predicateValue = llvm::CmpInst::FCMP_OLT;
          else if (predicate == "ole")
            predicateValue = llvm::CmpInst::FCMP_OLE;
          else if (predicate == "ogt")
            predicateValue = llvm::CmpInst::FCMP_OGT;
          else if (predicate == "oge")
            predicateValue = llvm::CmpInst::FCMP_OGE;
          else if (predicate == "ueq")
            predicateValue = llvm::CmpInst::FCMP_UEQ;
          else if (predicate == "une")
            predicateValue = llvm::CmpInst::FCMP_UNE;
          else if (predicate == "ult")
            predicateValue = llvm::CmpInst::FCMP_ULT;
          else if (predicate == "ule")
            predicateValue = llvm::CmpInst::FCMP_ULE;
          else if (predicate == "ugt")
            predicateValue = llvm::CmpInst::FCMP_UGT;
          else if (predicate == "uge")
            predicateValue = llvm::CmpInst::FCMP_UGE;
          else
            return builder::InvalidHandle;
          value = builder.fcmp(predicateValue, current, *lhs, *rhs);
        } else if (opcode == "call") {
          while (!body.atEnd() && body.at(TokenKind::Identifier) &&
                 isTypeKeyword(body.spelling()))
            body.advance();
          if (!body.at(TokenKind::GlobalName))
            return builder::InvalidHandle;
          std::string callee = stripSigil(body.spelling());
          body.advance();
          builder::Handle calleeFunction = builder::InvalidHandle;
          bool abiFunction = false;
          unsigned abiParamCount = 0;
          if (callee == "pllvm.meta.value_text_length" ||
              callee == "pllvm.meta.value_text_data" ||
              callee == "pllvm.meta.value_integer_data" ||
              callee == "pllvm.meta.value_float_data" ||
              callee == "pllvm.meta.value_kind" ||
              callee == "pllvm.meta.value_element_count") {
            abiFunction = true;
            abiParamCount = 1;
          } else if (callee == "pllvm.meta.value_element") {
            abiFunction = true;
            abiParamCount = 2;
          }
          if (abiFunction) {
            llvm::SmallVector<builder::Handle, 4> abiParams(abiParamCount, i64);
            builder::Handle abiType = builder.functionType(i64, abiParams);
            calleeFunction = builder.function(abiType, callee);
          } else {
            auto calleeDef = MetaFunctions.find(callee);
            if (calleeDef == MetaFunctions.end())
              return builder::InvalidHandle;
            calleeFunction = compileFunction(calleeDef->second);
          }
          if (calleeFunction == builder::InvalidHandle)
            return builder::InvalidHandle;
          if (!body.consume(TokenKind::LParen))
            return builder::InvalidHandle;
          llvm::SmallVector<builder::Handle, 4> callArguments;
          while (!body.atEnd() && !body.at(TokenKind::RParen)) {
            while (!body.atEnd() && body.at(TokenKind::Identifier) &&
                   isTypeKeyword(body.spelling()))
              body.advance();
            auto argument = operand(body);
            if (!argument)
              return builder::InvalidHandle;
            callArguments.push_back(*argument);
            if (!body.consume(TokenKind::Comma))
              break;
          }
          if (!body.consume(TokenKind::RParen))
            return builder::InvalidHandle;
          value = builder.call(current, calleeFunction, callArguments);
        } else {
          unsigned instructionOpcode = 0;
          if (opcode == "add")
            instructionOpcode = llvm::Instruction::Add;
          else if (opcode == "sub")
            instructionOpcode = llvm::Instruction::Sub;
          else if (opcode == "mul")
            instructionOpcode = llvm::Instruction::Mul;
          else if (opcode == "udiv")
            instructionOpcode = llvm::Instruction::UDiv;
          else if (opcode == "sdiv")
            instructionOpcode = llvm::Instruction::SDiv;
          else if (opcode == "urem")
            instructionOpcode = llvm::Instruction::URem;
          else if (opcode == "srem")
            instructionOpcode = llvm::Instruction::SRem;
          else if (opcode == "and")
            instructionOpcode = llvm::Instruction::And;
          else if (opcode == "or")
            instructionOpcode = llvm::Instruction::Or;
          else if (opcode == "xor")
            instructionOpcode = llvm::Instruction::Xor;
          else if (opcode == "shl")
            instructionOpcode = llvm::Instruction::Shl;
          else if (opcode == "lshr")
            instructionOpcode = llvm::Instruction::LShr;
          else if (opcode == "ashr")
            instructionOpcode = llvm::Instruction::AShr;
          else
            return builder::InvalidHandle;
          while (!body.atEnd() && body.at(TokenKind::Identifier) &&
                 isTypeKeyword(body.spelling()))
            body.advance();
          auto lhs = operand(body);
          if (!lhs || !body.consume(TokenKind::Comma))
            return builder::InvalidHandle;
          auto rhs = operand(body);
          if (!rhs)
            return builder::InvalidHandle;
          value = builder.instruction(instructionOpcode, current, {*lhs, *rhs},
                                      i64);
        }
        if (value == builder::InvalidHandle)
          return builder::InvalidHandle;
        values[result] = value;
        while (!body.atEnd() && def.Tokens->getLine(body.getIndex()) == line)
          body.advance();
        continue;
      }
      if (body.atKeyword("ret")) {
        body.advance();
        while (!body.atEnd() && body.at(TokenKind::Identifier) &&
               isTypeKeyword(body.spelling()))
          body.advance();
        auto result = operand(body);
        if (!result || builder.ret(current, *result) != builder::InvalidHandle)
          return builder::InvalidHandle;
        sawReturn = true;
        uint32_t line = def.Tokens->getLine(body.getIndex());
        while (!body.atEnd() && def.Tokens->getLine(body.getIndex()) == line)
          body.advance();
        continue;
      }
      if (body.atKeyword("store")) {
        body.advance();
        while (!body.atEnd() && body.at(TokenKind::Identifier) &&
               isTypeKeyword(body.spelling()))
          body.advance();
        auto stored = operand(body);
        if (!stored || !body.consume(TokenKind::Comma) ||
            !body.consumeKeyword("ptr"))
          return builder::InvalidHandle;
        auto pointer = operand(body);
        if (!pointer || builder.store(current, *stored, *pointer, 0, false) ==
                            builder::InvalidHandle)
          return builder::InvalidHandle;
        uint32_t line = def.Tokens->getLine(body.getIndex());
        while (!body.atEnd() && def.Tokens->getLine(body.getIndex()) == line)
          body.advance();
        continue;
      }
      if (body.atKeyword("br")) {
        body.advance();
        if (body.consumeKeyword("label")) {
          if (!body.at(TokenKind::LocalName))
            return builder::InvalidHandle;
          std::string target = stripSigil(body.spelling());
          auto found = blocks.find(target);
          if (found == blocks.end() ||
              builder.br(current, found->second) != builder::InvalidHandle)
            return builder::InvalidHandle;
        } else {
          while (!body.atEnd() && body.at(TokenKind::Identifier) &&
                 isTypeKeyword(body.spelling()))
            body.advance();
          auto condition = operand(body);
          if (!condition || !body.consume(TokenKind::Comma) ||
              !body.consumeKeyword("label") || !body.at(TokenKind::LocalName))
            return builder::InvalidHandle;
          std::string yesName = stripSigil(body.spelling());
          body.advance();
          if (!body.consume(TokenKind::Comma) ||
              !body.consumeKeyword("label") || !body.at(TokenKind::LocalName))
            return builder::InvalidHandle;
          std::string noName = stripSigil(body.spelling());
          auto yes = blocks.find(yesName);
          auto no = blocks.find(noName);
          if (yes == blocks.end() || no == blocks.end() ||
              builder.condBr(current, *condition, yes->second, no->second) ==
                  builder::InvalidHandle)
            return builder::InvalidHandle;
        }
        uint32_t line = def.Tokens->getLine(body.getIndex());
        while (!body.atEnd() && def.Tokens->getLine(body.getIndex()) == line)
          body.advance();
        continue;
      }
      if (body.at(TokenKind::Identifier) &&
          body.peek(1).Kind == TokenKind::Colon) {
        std::string label = body.spelling().str();
        auto found = blocks.find(label);
        if (found == blocks.end())
          return builder::InvalidHandle;
        current = found->second;
        body.advance(2);
        continue;
      }
      if (body.at(TokenKind::Identifier) || body.at(TokenKind::GlobalName) ||
          body.at(TokenKind::LocalName))
        return builder::InvalidHandle;
      body.advance();
    }
    if (!sawReturn) {
      compiling.erase(def.Name);
      return builder::InvalidHandle;
    }
    compiling.erase(def.Name);
    return function;
  };

  if (compileFunction(definition) == builder::InvalidHandle) {
    if (::getenv("PLLVM_DEBUG_JIT"))
      llvm::errs() << "JIT compile failed: " << builder.lastError() << "\n";
    return std::nullopt;
  }
  std::string errorText;
  if (!builder.verify(errorText)) {
    if (::getenv("PLLVM_DEBUG_JIT"))
      llvm::errs() << "JIT verify failed: " << errorText << "\n";
    return std::nullopt;
  }
  if (llvm::Error error = jit->addModule(builder.takeModule())) {
    llvm::consumeError(std::move(error));
    return std::nullopt;
  }
  llvm::SmallVector<int64_t, 4> callArguments;
  for (const llvm::APInt &argument : arguments)
    callArguments.push_back(static_cast<int64_t>(argument.getSExtValue()));
  auto value = jit->callInt(definition.Name, callArguments);
  if (!value) {
    llvm::consumeError(value.takeError());
    return std::nullopt;
  }
  return llvm::APInt(64, static_cast<uint64_t>(*value), true)
      .sextOrTrunc(returnBits ? returnBits : 64);
}
std::optional<llvm::APInt>
Sema::Impl::evaluateMetaFunction(llvm::StringRef name,
                                 llvm::ArrayRef<llvm::APInt> args,
                                 TokenIndex location) {
  llvm::SmallVector<meta::Value, 4> values;
  for (const llvm::APInt &argument : args)
    values.push_back(meta::Value::integer(argument));
  auto value = evaluateMetaFunctionValue(name, values, location);
  if (!value) {
    std::string message = llvm::toString(value.takeError());
    error(DiagnosticID::err_meta_type, location, {message});
    return std::nullopt;
  }
  if (value->Kind == meta::ValueKind::Integer)
    return value->Integer;
  if (value->Kind == meta::ValueKind::Float)
    return value->Float.bitcastToAPInt();
  error(DiagnosticID::err_meta_type, location,
        {"meta function '" + name.str() + "' does not return a scalar"});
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
  auto tagOf = [&](NodeId item) -> std::string {
    Cursor cursor(this->syntax().Tokens,
                  this->syntax().Tree.getTokenIndex(item),
                  this->syntax().Tree.getEndTokenIndex(item));
    if (!cursor.consume(TokenKind::MetadataName))
      return {};
    cursor.consume(TokenKind::Equal);
    while (cursor.atKeyword("distinct"))
      cursor.advance();
    if (!cursor.at(TokenKind::MetadataName))
      return {};
    llvm::StringRef spelling = cursor.spelling();
    if (!spelling.starts_with("!DI"))
      return {};
    return spelling.drop_front().str();
  };
  auto debugKindForTag =
      [](llvm::StringRef tag) -> std::optional<semir::DebugMetadataKind> {
    return llvm::StringSwitch<std::optional<semir::DebugMetadataKind>>(tag)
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

  llvm::SmallVector<Pending, 0> pending;
  for (NodeId item : this->syntax().Items) {
    NodeKind kind = this->syntax().Tree.getNodeKind(item);
    if (kind != NodeKind::MetadataDefinition && kind != NodeKind::NamedMetadata)
      continue;
    Cursor cursor(this->syntax().Tokens,
                  this->syntax().Tree.getTokenIndex(item),
                  this->syntax().Tree.getEndTokenIndex(item));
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
    Pending entry;
    entry.Item = item;
    entry.Name = name;
    entry.Named = kind == NodeKind::NamedMetadata;
    entry.Tag = tagOf(item);
    if (!entry.Named && !entry.Tag.empty() && entry.Tag != "DIExpression") {
      if (auto kind = debugKindForTag(entry.Tag)) {
        semir::DebugMetadata node;
        node.Kind = *kind;
        node.FromSource = true;
        entry.DebugID = Module.DebugMetadata.add(std::move(node));
        semir::Metadata wrapper;
        wrapper.Kind = semir::MetadataKind::Debug;
        wrapper.Data0 = entry.DebugID.getRawEncoding();
        Module.Metadata.get(id) = wrapper;
      }
    }
    pending.push_back(std::move(entry));
  }

  std::function<void(Cursor &, semir::Metadata &)> parseDiExpressionBody;
  parseDiExpressionBody = [&](Cursor &cursor, semir::Metadata &node) {
    node.Kind = semir::MetadataKind::DIExpression;
    if (!cursor.consume(TokenKind::LParen))
      return;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
      if (cursor.at(TokenKind::Identifier)) {
        unsigned operation =
            llvm::dwarf::getOperationEncoding(cursor.spelling());
        if (operation == 0) {
          error(DiagnosticID::err_unsupported_construct, cursor.getIndex(),
                {"DIExpression operand '" + cursor.spelling().str() + "'"});
        } else {
          node.IntOperands.push_back(operation);
        }
        cursor.advance();
      } else if (cursor.at(TokenKind::Integer)) {
        uint64_t value = 0;
        cursor.spelling().getAsInteger(0, value);
        node.IntOperands.push_back(value);
        cursor.advance();
      } else {
        cursor.advance();
      }
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    cursor.consume(TokenKind::RParen);
  };

  std::function<semir::MetadataId(Cursor &)> parseMetadataValue;
  parseMetadataValue = [&](Cursor &cursor) -> semir::MetadataId {
    if (cursor.at(TokenKind::MetadataName) &&
        cursor.spelling().starts_with("!DI")) {
      std::string tag = cursor.spelling().drop_front().str();
      if (tag != "DIExpression") {
        error(DiagnosticID::err_unsupported_construct, cursor.getIndex(),
              {"inline metadata node !" + tag});
        cursor.advance();
        semir::Metadata node;
        node.Kind = semir::MetadataKind::Node;
        return Module.Metadata.add(node);
      }
      cursor.advance();
      semir::Metadata node;
      parseDiExpressionBody(cursor, node);
      return Module.Metadata.add(node);
    }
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
    if (cursor.at(TokenKind::Identifier) &&
        cursor.peek(1).Kind == TokenKind::GlobalName) {
      cursor.advance();
    }
    if (cursor.at(TokenKind::GlobalName)) {
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Global;
      llvm::StringRef valueName = cursor.spelling();
      if (valueName.starts_with("@"))
        valueName = valueName.drop_front();
      node.Name = Module.Names.add(valueName);
      cursor.advance();
      return Module.Metadata.add(node);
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
          {semir::MetadataKind::Null, semir::NameId(), 0, 0, 0, {}, {}});
    }
    if (cursor.at(TokenKind::Identifier) &&
        isFloatTypeName(cursor.spelling())) {
      semir::FloatKind kind = getFloatKind(cursor.spelling());
      cursor.advance();
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Float;
      node.Data0 = static_cast<uint32_t>(kind);
      if (cursor.at(TokenKind::Float)) {
        const llvm::fltSemantics &semantics = getFloatSemantics(kind);
        llvm::APFloat value(semantics);
        llvm::Expected<llvm::APFloat::opStatus> status =
            value.convertFromString(cursor.spelling(),
                                    llvm::APFloat::rmNearestTiesToEven);
        if (status) {
          llvm::APInt bits = value.bitcastToAPInt();
          if (bits.getBitWidth() <= 64)
            node.IntValue = bits.getZExtValue();
        } else {
          llvm::consumeError(status.takeError());
        }
        cursor.advance();
      }
      return Module.Metadata.add(node);
    }
    if (cursor.atKeyword("distinct")) {
      cursor.advance();
      semir::MetadataId id = parseMetadataValue(cursor);
      semir::Metadata &node = Module.Metadata.get(id);
      if (node.Kind == semir::MetadataKind::Node)
        node.Kind = semir::MetadataKind::DistinctNode;
      return id;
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

  auto debugIdForMetadata =
      [&](semir::MetadataId id) -> semir::DebugMetadataId {
    if (!id.isValid())
      return {};
    const semir::Metadata &node = Module.Metadata.get(id);
    if (node.Kind == semir::MetadataKind::Debug)
      return semir::DebugMetadataId(node.Data0);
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
  auto parseDiValue = [&](Cursor &cursor) -> DiValue {
    DiValue value;
    if (cursor.at(TokenKind::MetadataName) &&
        cursor.spelling().starts_with("!DI")) {
      std::string tag = cursor.spelling().drop_front().str();
      if (tag != "DIExpression") {
        error(DiagnosticID::err_unsupported_construct, cursor.getIndex(),
              {"inline metadata node !" + tag});
        cursor.advance();
        value.ValueKind = DiValue::Kind::Metadata;
        semir::Metadata node;
        node.Kind = semir::MetadataKind::Node;
        value.Metadata = Module.Metadata.add(node);
        return value;
      }
      cursor.advance();
      semir::Metadata node;
      parseDiExpressionBody(cursor, node);
      value.ValueKind = DiValue::Kind::Metadata;
      value.Metadata = Module.Metadata.add(node);
      return value;
    }
    if (cursor.at(TokenKind::MetadataName) || cursor.at(TokenKind::Exclaim)) {
      value.ValueKind = DiValue::Kind::Metadata;
      value.Metadata = parseMetadataValue(cursor);
      if (value.Metadata.isValid() &&
          Module.Metadata.get(value.Metadata).Kind == semir::MetadataKind::Null)
        value.IsNull = true;
      return value;
    }
    if (cursor.at(TokenKind::String)) {
      value.ValueKind = DiValue::Kind::String;
      value.Text = unquote(cursor.spelling());
      cursor.advance();
      return value;
    }
    if (cursor.atKeyword("true") || cursor.atKeyword("false")) {
      value.ValueKind = DiValue::Kind::Boolean;
      value.Boolean = cursor.atKeyword("true");
      cursor.advance();
      return value;
    }
    if (cursor.at(TokenKind::Minus) || cursor.at(TokenKind::Integer)) {
      value.ValueKind = DiValue::Kind::Integer;
      bool negative = cursor.consume(TokenKind::Minus);
      if (cursor.at(TokenKind::Integer)) {
        cursor.spelling().getAsInteger(0, value.Integer);
        cursor.advance();
      }
      if (negative)
        value.Integer =
            static_cast<uint64_t>(-static_cast<int64_t>(value.Integer));
      return value;
    }
    if (cursor.at(TokenKind::Identifier)) {
      value.ValueKind = DiValue::Kind::Identifier;
      value.Text = cursor.spelling().str();
      cursor.advance();
      return value;
    }
    return value;
  };
  auto fieldError = [&](TokenIndex location, llvm::StringRef tag,
                        llvm::StringRef field) {
    error(DiagnosticID::err_unsupported_construct, location,
          {"!" + tag.str() + " field " + field.str()});
  };
  auto takeString = [&](DiValue &value, semir::NameId &slot, TokenIndex loc,
                        llvm::StringRef tag, llvm::StringRef field) {
    if (value.ValueKind != DiValue::Kind::String)
      return fieldError(loc, tag, field);
    slot = Module.Names.add(value.Text);
  };
  auto takeDebug = [&](DiValue &value, semir::DebugMetadataId &slot,
                       TokenIndex loc, llvm::StringRef tag,
                       llvm::StringRef field) {
    if (value.IsNull) {
      slot = semir::DebugMetadataId();
      return;
    }
    semir::DebugMetadataId id = debugIdForMetadata(value.Metadata);
    if (!id.isValid())
      return fieldError(loc, tag, field);
    slot = id;
  };
  auto takeUInt = [&](DiValue &value, uint32_t &slot, TokenIndex loc,
                      llvm::StringRef tag, llvm::StringRef field) {
    if (value.ValueKind != DiValue::Kind::Integer)
      return fieldError(loc, tag, field);
    slot = static_cast<uint32_t>(value.Integer);
  };
  auto takeBool = [&](DiValue &value, bool &slot, TokenIndex loc,
                      llvm::StringRef tag, llvm::StringRef field) {
    if (value.ValueKind != DiValue::Kind::Boolean)
      return fieldError(loc, tag, field);
    slot = value.Boolean;
  };
  auto takeElements = [&](DiValue &value, semir::DebugMetadata &node,
                          TokenIndex loc, llvm::StringRef tag,
                          llvm::StringRef field) {
    if (value.ValueKind != DiValue::Kind::Metadata || value.IsNull)
      return fieldError(loc, tag, field);
    node.ElementsMetadata = value.Metadata;
  };
  auto parseFlags = [&](Cursor &cursor, bool subprogram) -> uint32_t {
    uint32_t bits = 0;
    do {
      if (!cursor.at(TokenKind::Identifier))
        break;
      llvm::StringRef name = cursor.spelling();
      bits |= subprogram
                  ? static_cast<uint32_t>(llvm::DISubprogram::getFlag(name))
                  : static_cast<uint32_t>(llvm::DINode::getFlag(name));
      cursor.advance();
    } while (cursor.consume(TokenKind::Pipe));
    return bits;
  };
  auto emissionKind = [](llvm::StringRef name) -> uint32_t {
    return llvm::StringSwitch<uint32_t>(name)
        .Case("NoDebug", 0)
        .Case("FullDebug", 1)
        .Case("LineTablesOnly", 2)
        .Case("DebugDirectivesOnly", 3)
        .Default(1);
  };

  auto parseDebugFields = [&](llvm::StringRef tag, Cursor &cursor,
                              semir::DebugMetadata &node) {
    while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
      if (!cursor.at(TokenKind::Identifier)) {
        cursor.advance();
        continue;
      }
      TokenIndex fieldIndex = cursor.getIndex();
      std::string field = cursor.spelling().str();
      cursor.advance();
      if (!cursor.consume(TokenKind::Colon)) {
        fieldError(fieldIndex, tag, field);
        break;
      }
      if (field == "flags") {
        node.FlagsBits = parseFlags(cursor, false);
      } else if (field == "spFlags") {
        node.SubprogramFlags = parseFlags(cursor, true);
      } else if (field == "cc") {
        if (cursor.at(TokenKind::Identifier)) {
          node.CallingConv =
              llvm::dwarf::getCallingConvention(cursor.spelling());
          cursor.advance();
        } else {
          DiValue value = parseDiValue(cursor);
          takeUInt(value, node.CallingConv, fieldIndex, tag, field);
        }
      } else if (field == "tag") {
        if (cursor.at(TokenKind::Identifier)) {
          node.Tag = llvm::dwarf::getTag(cursor.spelling());
          cursor.advance();
        } else {
          DiValue value = parseDiValue(cursor);
          takeUInt(value, node.Tag, fieldIndex, tag, field);
        }
      } else if (field == "language") {
        if (cursor.at(TokenKind::Identifier)) {
          node.Language = llvm::dwarf::getLanguage(cursor.spelling());
          cursor.advance();
        } else {
          DiValue value = parseDiValue(cursor);
          takeUInt(value, node.Language, fieldIndex, tag, field);
        }
      } else if (field == "encoding") {
        if (cursor.at(TokenKind::Identifier)) {
          node.Encoding = llvm::dwarf::getAttributeEncoding(cursor.spelling());
          cursor.advance();
        } else {
          DiValue value = parseDiValue(cursor);
          takeUInt(value, node.Encoding, fieldIndex, tag, field);
        }
      } else if (field == "emissionKind") {
        if (cursor.at(TokenKind::Identifier)) {
          node.EmissionKind = emissionKind(cursor.spelling());
          cursor.advance();
        } else {
          DiValue value = parseDiValue(cursor);
          takeUInt(value, node.EmissionKind, fieldIndex, tag, field);
        }
      } else {
        DiValue value = parseDiValue(cursor);
        if (field == "name")
          takeString(value, node.Name, fieldIndex, tag, field);
        else if (field == "linkageName")
          takeString(value, node.LinkageName, fieldIndex, tag, field);
        else if (field == "filename" || field == "directory") {
          semir::NameId &slot =
              field == "filename" ? node.Name : node.Directory;
          takeString(value, slot, fieldIndex, tag, field);
        } else if (field == "producer")
          takeString(value, node.Producer, fieldIndex, tag, field);
        else if (field == "identifier")
          takeString(value, node.Identifier, fieldIndex, tag, field);
        else if (field == "checksumkind")
          takeString(value, node.ChecksumKind, fieldIndex, tag, field);
        else if (field == "checksum")
          takeString(value, node.Checksum, fieldIndex, tag, field);
        else if (field == "source")
          takeString(value, node.SourceFile, fieldIndex, tag, field);
        else if (field == "file")
          takeDebug(value, node.File, fieldIndex, tag, field);
        else if (field == "scope")
          takeDebug(value, node.Scope, fieldIndex, tag, field);
        else if (field == "type")
          takeDebug(value, node.Type, fieldIndex, tag, field);
        else if (field == "baseType")
          takeDebug(value, node.Base, fieldIndex, tag, field);
        else if (field == "inlinedAt")
          takeDebug(value, node.InlinedAt, fieldIndex, tag, field);
        else if (field == "unit")
          takeDebug(value, node.Unit, fieldIndex, tag, field);
        else if (field == "var")
          takeDebug(value, node.Var, fieldIndex, tag, field);
        else if (field == "expr") {
          if (value.ValueKind != DiValue::Kind::Metadata || value.IsNull)
            fieldError(fieldIndex, tag, field);
          else
            node.Expr = value.Metadata;
        } else if (field == "isOptimized")
          takeBool(value, node.IsOptimized, fieldIndex, tag, field);
        else if (field == "isLocal")
          takeBool(value, node.IsLocal, fieldIndex, tag, field);
        else if (field == "isDefinition")
          takeBool(value, node.IsDefinition, fieldIndex, tag, field);
        else if (field == "isImplicitCode")
          takeBool(value, node.IsImplicitCode, fieldIndex, tag, field);
        else if (field == "exportSymbols")
          node.FlagsBits = value.Boolean ? 1 : 0;
        else if (field == "line")
          takeUInt(value, node.Line, fieldIndex, tag, field);
        else if (field == "column")
          takeUInt(value, node.Column, fieldIndex, tag, field);
        else if (field == "size")
          takeUInt(value, node.SizeInBits, fieldIndex, tag, field);
        else if (field == "align")
          takeUInt(value, node.AlignInBits, fieldIndex, tag, field);
        else if (field == "offset")
          takeUInt(value, node.OffsetInBits, fieldIndex, tag, field);
        else if (field == "runtimeVersion")
          takeUInt(value, node.RuntimeVersion, fieldIndex, tag, field);
        else if (field == "runtimeLang")
          takeUInt(value, node.Language, fieldIndex, tag, field);
        else if (field == "arg")
          takeUInt(value, node.ArgNumber, fieldIndex, tag, field);
        else if (field == "scopeLine")
          takeUInt(value, node.ScopeLine, fieldIndex, tag, field);
        else if (field == "discriminator")
          takeUInt(value, node.Discriminator, fieldIndex, tag, field);
        else if (field == "dwarfAddressSpace")
          takeUInt(value, node.DwarfAddressSpace, fieldIndex, tag, field);
        else if (field == "types" || field == "elements")
          takeElements(value, node, fieldIndex, tag, field);
        else
          fieldError(fieldIndex, tag, field);
      }
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
  };

  auto parseGenericEntry = [&](const Pending &entry) {
    Cursor cursor(this->syntax().Tokens,
                  this->syntax().Tree.getTokenIndex(entry.Item),
                  this->syntax().Tree.getEndTokenIndex(entry.Item));
    cursor.advance();
    cursor.consume(TokenKind::Equal);
    bool distinct = false;
    while (cursor.atKeyword("distinct")) {
      distinct = true;
      cursor.advance();
    }
    semir::MetadataId id = MetadataDefs[entry.Name];
    if (entry.Named) {
      cursor.consume(TokenKind::Exclaim);
      if (!cursor.consume(TokenKind::LBrace))
        return;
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
      return;
    }
    // Constructor-like metadata nodes are parsed in the second pass so that
    // field tuples are available before debug nodes reference them.
    if (cursor.at(TokenKind::MetadataName) && !entry.Tag.empty())
      return;
    if (!cursor.consume(TokenKind::Exclaim))
      return;
    if (!cursor.consume(TokenKind::LBrace))
      return;
    semir::Metadata node;
    node.Kind = distinct ? semir::MetadataKind::DistinctNode
                         : semir::MetadataKind::Node;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
      node.Operands.push_back(parseMetadataValue(cursor));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    cursor.consume(TokenKind::RBrace);
    Module.Metadata.get(id) = std::move(node);
  };
  auto parseDebugEntry = [&](const Pending &entry) {
    if (entry.Named || entry.Tag.empty())
      return;
    Cursor cursor(this->syntax().Tokens,
                  this->syntax().Tree.getTokenIndex(entry.Item),
                  this->syntax().Tree.getEndTokenIndex(entry.Item));
    cursor.advance();
    cursor.consume(TokenKind::Equal);
    while (cursor.atKeyword("distinct"))
      cursor.advance();
    semir::MetadataId id = MetadataDefs[entry.Name];
    std::string tag = entry.Tag;
    TokenIndex tagIndex = cursor.getIndex();
    cursor.advance();
    if (tag == "DIExpression") {
      semir::Metadata node;
      parseDiExpressionBody(cursor, node);
      Module.Metadata.get(id) = std::move(node);
      return;
    }
    if (!entry.DebugID.isValid()) {
      error(DiagnosticID::err_unsupported_construct, tagIndex, {"!" + tag});
      return;
    }
    if (!cursor.consume(TokenKind::LParen)) {
      error(DiagnosticID::err_expected_token, cursor.getIndex(),
            {"(", cursor.spelling().str()});
      return;
    }
    semir::DebugMetadata &node = Module.DebugMetadata.get(entry.DebugID);
    parseDebugFields(tag, cursor, node);
    cursor.consume(TokenKind::RParen);
  };
  for (const Pending &entry : pending)
    parseGenericEntry(entry);
  for (const Pending &entry : pending)
    parseDebugEntry(entry);
}

void Sema::Impl::prepareFunctions() {
  for (NodeId item : Parsed.Items) {
    NodeKind kind = this->syntax().Tree.getNodeKind(item);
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
                                           semir::DLLStorageClass &dllStorage,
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
    } else if (word == "dllimport") {
      dllStorage = semir::DLLStorageClass::Import;
      cursor.advance();
    } else if (word == "dllexport") {
      dllStorage = semir::DLLStorageClass::Export;
      cursor.advance();
    } else {
      break;
    }
  }
}

bool Sema::Impl::isAttributeKeyword(llvm::StringRef spelling) const {
  return isKnownAttributeName(spelling);
}

bool Sema::Impl::isTypeKeyword(llvm::StringRef spelling) const {
  return spelling == "void" || spelling == "ptr" || spelling == "label" ||
         spelling == "token" || spelling == "metadata" || spelling == "str" ||
         spelling == "list" || spelling == "target" || spelling == "vscale" ||
         isIntegerTypeName(spelling) || isByteTypeName(spelling) ||
         isFloatTypeName(spelling);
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
    // A quoted attribute name may carry a quoted value: "name"="value".
    // Keep it as one string attribute rather than emitting both sides as
    // independent bare attributes.
    if (cursor.consume(TokenKind::Equal) && cursor.at(TokenKind::String)) {
      std::string value = unquote(cursor.spelling());
      cursor.advance();
      text += "=" + value;
    }
    semir::Attribute attr;
    attr.Kind = semir::AttributeKind::String;
    attr.Name = Module.Names.add(text);
    return Module.Attributes.add(attr);
  }
  if (!cursor.at(TokenKind::Identifier) && !cursor.at(TokenKind::AttrGroup))
    return {};
  TokenIndex attributeLocation = cursor.getIndex();
  std::string name = cursor.spelling().str();
  cursor.advance();
  if (const DialectFeature *feature = findDialectFeature(name)) {
    if (!dialectFeatureAvailable(name, ConfigData.getLLVMVersion(), channel()))
      error(DiagnosticID::err_feature_requires_llvm, attributeLocation,
            {name, std::to_string(feature->RequiredMajor),
             std::to_string(ConfigData.getLLVMVersion())});
  }
  semir::Attribute attr;
  attr.Kind = semir::AttributeKind::Enum;
  attr.Name = Module.Names.add(name);
  if (name == "uwtable")
    attr.Kind = semir::AttributeKind::UWTable;
  else if (name == "denormal_fpenv")
    attr.Kind = semir::AttributeKind::DenormalFPEnv;
  else if (name == "dead_on_return")
    attr.Kind = semir::AttributeKind::DeadOnReturn;
  auto parseUnsigned = [&]() -> uint64_t {
    uint64_t value = 0;
    if (cursor.at(TokenKind::Integer))
      cursor.spelling().getAsInteger(10, value);
    cursor.advance();
    return value;
  };
  auto parseUnsignedList = [&]() {
    llvm::SmallVector<uint64_t, 0> values;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
      if (cursor.at(TokenKind::Integer))
        values.push_back(parseUnsigned());
      else
        cursor.advance();
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    return values;
  };
  if (cursor.at(TokenKind::LParen)) {
    cursor.advance();
    if (name == "memory") {
      attr.Kind = semir::AttributeKind::Memory;
      // Two bits per location in IRMemLocation order: argmem,
      // inaccessiblemem, errnomem, other, target_mem0, target_mem1.
      constexpr unsigned LocationCount = 6;
      uint32_t effects = 0;
      auto parseModRef = [&](llvm::StringRef text, uint32_t &info) -> bool {
        info = llvm::StringSwitch<uint32_t>(text)
                   .Case("none", 0)
                   .Case("read", 1)
                   .Case("write", 2)
                   .Case("readwrite", 3)
                   .Default(4);
        return info != 4;
      };
      auto setLocation = [&](unsigned location, uint32_t info) {
        effects &= ~(3u << (location * 2));
        effects |= info << (location * 2);
      };
      auto parseLocation = [&](llvm::StringRef text,
                               unsigned &location) -> bool {
        if (text == "argmem")
          location = 0;
        else if (text == "inaccessiblemem")
          location = 1;
        else if (text == "errnomem")
          location = 2;
        else if (text == "othermem")
          location = 3;
        else if (text == "target_mem0")
          location = 4;
        else if (text == "target_mem1")
          location = 5;
        else
          return false;
        return true;
      };
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
        std::string key = cursor.spelling().str();
        cursor.advance();
        uint32_t info = 0;
        unsigned location = 0;
        if (parseModRef(key, info)) {
          for (unsigned i = 0; i != LocationCount; ++i)
            if ((effects & (3u << (i * 2))) == 0)
              setLocation(i, info);
        } else if (parseLocation(key, location) &&
                   cursor.consume(TokenKind::Colon)) {
          std::string access = cursor.spelling().str();
          cursor.advance();
          if (!parseModRef(access, info))
            info = 3;
          setLocation(location, info);
        }
        cursor.consume(TokenKind::Comma);
      }
      attr.Data0 = effects;
    } else if (name == "captures") {
      attr.Kind = semir::AttributeKind::Captures;
      uint32_t other = 0;
      uint32_t ret = 0;
      bool inRet = false;
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
        std::string component = cursor.spelling().str();
        cursor.advance();
        if (component == "ret" && cursor.consume(TokenKind::Colon)) {
          inRet = true;
          continue;
        }
        uint32_t bits = 0;
        if (component == "none")
          bits = 0;
        else if (component == "address")
          bits = 3;
        else if (component == "address_is_null")
          bits = 1;
        else if (component == "provenance")
          bits = 12;
        else if (component == "read_provenance")
          bits = 4;
        else if (component == "all")
          bits = 15;
        if (inRet)
          ret |= bits;
        else
          other |= bits;
        cursor.consume(TokenKind::Comma);
      }
      attr.Data0 = (other << 4) | ret;
    } else if (name == "allocsize") {
      attr.Kind = semir::AttributeKind::AllocSize;
      llvm::SmallVector<uint64_t, 0> values = parseUnsignedList();
      if (!values.empty())
        attr.Value = values[0];
      if (values.size() > 1)
        attr.Values.push_back(values[1]);
    } else if (name == "vscale_range") {
      attr.Kind = semir::AttributeKind::VScaleRange;
      llvm::SmallVector<uint64_t, 0> values = parseUnsignedList();
      if (!values.empty())
        attr.Value = values[0];
      if (values.size() > 1)
        attr.Values.push_back(values[1]);
    } else if (name == "range") {
      attr.Kind = semir::AttributeKind::Range;
      if (isTypeStart(cursor.peek()))
        attr.Type = parseType(cursor);
      std::string payload;
      bool pendingSign = false;
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
        TokenKind kind = cursor.peek().Kind;
        if (kind == TokenKind::Comma) {
          cursor.advance();
          continue;
        }
        if (kind == TokenKind::Minus || kind == TokenKind::Plus) {
          payload += cursor.spelling().str();
          pendingSign = true;
          cursor.advance();
          continue;
        }
        if (!payload.empty() && !pendingSign)
          payload += ' ';
        payload += cursor.spelling().str();
        pendingSign = false;
        cursor.advance();
      }
      attr.Text = Module.Names.add(payload);
    } else if (name == "allockind") {
      attr.Kind = semir::AttributeKind::AllocKind;
      std::string payload;
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
        if (!payload.empty())
          payload += ' ';
        if (cursor.at(TokenKind::String))
          payload += unquote(cursor.spelling());
        else
          payload += cursor.spelling().str();
        cursor.advance();
      }
      attr.Text = Module.Names.add(payload);
    } else if (name == "nofpclass") {
      attr.Kind = semir::AttributeKind::NoFPClass;
      uint32_t mask = 0;
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
        llvm::StringRef component = cursor.spelling();
        uint32_t bits = llvm::StringSwitch<uint32_t>(component)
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
        mask |= bits;
        cursor.advance();
      }
      attr.Data0 = mask;
    } else if (name == "align") {
      attr.Kind = semir::AttributeKind::Alignment;
      attr.Value = parseUnsigned();
    } else if (name == "alignstack") {
      attr.Kind = semir::AttributeKind::StackAlignment;
      attr.Value = parseUnsigned();
    } else if (name == "dereferenceable") {
      attr.Kind = semir::AttributeKind::Dereferenceable;
      attr.Value = parseUnsigned();
    } else if (name == "dereferenceable_or_null") {
      attr.Kind = semir::AttributeKind::DereferenceableOrNull;
      attr.Value = parseUnsigned();
    } else if (name == "elementtype") {
      attr.Kind = semir::AttributeKind::ElementType;
      if (isTypeStart(cursor.peek()))
        attr.Type = parseType(cursor);
    } else if (name == "initializes") {
      attr.Kind = semir::AttributeKind::Initializes;
      std::string payload;
      unsigned depth = 0;
      while (!cursor.atEnd()) {
        if (cursor.at(TokenKind::RParen)) {
          if (depth == 0)
            break;
          --depth;
          payload += ')';
        } else if (cursor.at(TokenKind::LParen)) {
          ++depth;
          payload += '(';
        } else if (cursor.at(TokenKind::Comma)) {
          payload += ',';
        } else if (cursor.at(TokenKind::Integer) ||
                   cursor.at(TokenKind::Minus) || cursor.at(TokenKind::Plus)) {
          payload += cursor.spelling().str();
        }
        cursor.advance();
      }
      attr.Text = Module.Names.add(payload);
    } else if (name == "uwtable") {
      attr.Kind = semir::AttributeKind::UWTable;
      if (cursor.atKeyword("sync")) {
        attr.Value = 1;
        cursor.advance();
      } else if (cursor.atKeyword("async")) {
        attr.Value = 2;
        cursor.advance();
      } else if (cursor.consume(TokenKind::LParen)) {
        if (cursor.atKeyword("sync"))
          attr.Value = 1;
        else if (cursor.atKeyword("async"))
          attr.Value = 2;
        while (!cursor.atEnd() && !cursor.at(TokenKind::RParen))
          cursor.advance();
        cursor.consume(TokenKind::RParen);
      }
      if (cursor.at(TokenKind::RParen))
        cursor.advance();
    } else if (name == "denormal_fpenv") {
      attr.Kind = semir::AttributeKind::DenormalFPEnv;
      std::string payload;
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
        if (!payload.empty() && cursor.at(TokenKind::Comma))
          payload += ',';
        else if (cursor.at(TokenKind::Colon))
          payload += ':';
        else if (cursor.at(TokenKind::Pipe))
          payload += '|';
        else if (!cursor.at(TokenKind::Comma))
          payload += cursor.spelling().str();
        cursor.advance();
      }
      attr.Text = Module.Names.add(payload);
    } else if (name == "dead_on_return") {
      attr.Kind = semir::AttributeKind::DeadOnReturn;
      if (cursor.at(TokenKind::Integer)) {
        attr.Value = parseUnsigned();
        attr.Values.push_back(1);
      }
    } else if (name == "byval" || name == "byref" || name == "sret" ||
               name == "preallocated" || name == "inalloca") {
      attr.Kind = name == "byval"      ? semir::AttributeKind::ByVal
                  : name == "byref"    ? semir::AttributeKind::ByRef
                  : name == "sret"     ? semir::AttributeKind::StructRet
                  : name == "inalloca" ? semir::AttributeKind::InAlloca
                                       : semir::AttributeKind::Preallocated;
      if (isTypeStart(cursor.peek())) {
        attr.Type = parseType(cursor);
        attr.Types.push_back(attr.Type);
      }
      // Optional trailing alignment operand.
      if (cursor.consume(TokenKind::Comma))
        attr.Value = parseUnsigned();
    } else {
      // Preserve unknown parenthesized payloads instead of silently dropping
      // them. Known LLVM attributes use the structured kinds above.
      std::string payload;
      while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
        if (!payload.empty())
          payload += ' ';
        payload += cursor.spelling().str();
        cursor.advance();
      }
      attr.Kind = semir::AttributeKind::String;
      attr.Name = Module.Names.add(name + "=" + payload);
    }
    cursor.consume(TokenKind::RParen);
    return Module.Attributes.add(attr);
  }
  if (name == "align" && cursor.at(TokenKind::Integer)) {
    attr.Kind = semir::AttributeKind::Alignment;
    attr.Value = parseUnsigned();
    return Module.Attributes.add(attr);
  }
  if (cursor.consume(TokenKind::Equal)) {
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

void Sema::Impl::parseFunctionHeader(NodeId node, FunctionInfo &info) {
  Cursor cursor(this->syntax().Tokens, this->syntax().Tree.getTokenIndex(node),
                this->syntax().Tree.getEndTokenIndex(node));
  bool isDefinition =
      this->syntax().Tree.getNodeKind(node) == NodeKind::FunctionDefinition;
  if (!cursor.consumeKeyword(isDefinition ? "define" : "declare")) {
    error(DiagnosticID::err_expected_token, cursor.getIndex(),
          {isDefinition ? "define" : "declare", cursor.spelling().str()});
    return;
  }

  semir::Linkage linkage = semir::Linkage::External;
  semir::Visibility visibility = semir::Visibility::Default;
  semir::DLLStorageClass dllStorage = semir::DLLStorageClass::Default;
  bool dsoLocal = false;
  parseLinkageAndVisibility(cursor, linkage, visibility, dllStorage, dsoLocal);

  semir::CallingConv cc = semir::CallingConv::C;
  while (!cursor.atEnd()) {
    llvm::StringRef convention = cursor.spelling();
    if (convention == "cc") {
      cursor.advance();
      uint64_t value = 0;
      cursor.spelling().getAsInteger(10, value);
      cc = static_cast<semir::CallingConv>(value);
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
    cc = static_cast<semir::CallingConv>(*named);
    cursor.advance();
  }

  auto consumeAttributeNodes =
      [&](llvm::SmallVectorImpl<semir::AttributeId> &attributes,
          bool stopAtBrace) -> bool {
    for (NodeId child : this->syntax().Tree.children(node)) {
      if (this->syntax().Tree.getNodeKind(child) != NodeKind::AttributeList)
        continue;
      if (cursor.getIndex().getRawEncoding() <
              this->syntax().Tree.getTokenIndex(child).getRawEncoding() ||
          cursor.getIndex().getRawEncoding() >
              this->syntax().Tree.getEndTokenIndex(child).getRawEncoding())
        continue;
      Cursor attributeCursor(this->syntax().Tokens,
                             this->syntax().Tree.getTokenIndex(child),
                             this->syntax().Tree.getEndTokenIndex(child));
      parseAttributes(attributeCursor, attributes, stopAtBrace);
      cursor.advanceTo(TokenIndex(
          this->syntax().Tree.getEndTokenIndex(child).getRawEncoding() + 1));
      return true;
    }
    return false;
  };

  uint8_t headerUnnamedAddr = 0;
  while (!cursor.atEnd()) {
    if (cursor.atKeyword("unnamed_addr")) {
      headerUnnamedAddr = 1;
      cursor.advance();
    } else if (cursor.atKeyword("local_unnamed_addr")) {
      headerUnnamedAddr = 2;
      cursor.advance();
    } else {
      break;
    }
  }

  llvm::SmallVector<semir::AttributeId, 0> returnAttrs;
  if (!consumeAttributeNodes(returnAttrs, false)) {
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
  }

  if (cursor.atEnd()) {
    error(DiagnosticID::err_unexpected_eof, cursor.getIndex());
    return;
  }
  NodeId returnTypeNode;
  for (NodeId child : this->syntax().Tree.children(node)) {
    if (this->syntax().Tree.getNodeKind(child) != NodeKind::Type)
      continue;
    returnTypeNode = child;
  }
  if (returnTypeNode.isValid())
    cursor = Cursor(this->syntax().Tokens,
                    this->syntax().Tree.getTokenIndex(returnTypeNode),
                    this->syntax().Tree.getEndTokenIndex(node));
  semir::TypeId returnType = parseType(cursor);
  validateRuntimeType(returnType, cursor.getIndex());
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
  NodeId parameterListNode;
  for (NodeId child : this->syntax().Tree.children(node))
    if (this->syntax().Tree.getNodeKind(child) == NodeKind::ParameterList)
      parameterListNode = child;
  if (parameterListNode.isValid()) {
    if (!expect(cursor, TokenKind::LParen, "("))
      return;
    for (uint32_t i = this->syntax()
                          .Tree.getTokenIndex(parameterListNode)
                          .getRawEncoding();
         i <= this->syntax()
                  .Tree.getEndTokenIndex(parameterListNode)
                  .getRawEncoding();
         ++i)
      if (this->syntax().Tokens.getToken(TokenIndex(i)).Kind ==
          TokenKind::Ellipsis)
        varArg = true;
    for (NodeId parameter : this->syntax().Tree.children(parameterListNode)) {
      if (this->syntax().Tree.getNodeKind(parameter) != NodeKind::Parameter)
        continue;
      llvm::SmallVector<semir::AttributeId, 0> attrs;
      NodeId typeNode;
      for (NodeId child : this->syntax().Tree.children(parameter)) {
        NodeKind kind = this->syntax().Tree.getNodeKind(child);
        if (kind == NodeKind::AttributeList) {
          Cursor attributeCursor(this->syntax().Tokens,
                                 this->syntax().Tree.getTokenIndex(child),
                                 this->syntax().Tree.getEndTokenIndex(child));
          parseAttributes(attributeCursor, attrs, false);
        } else if (kind == NodeKind::Type) {
          if (this->syntax().Tree.getTokenIndex(child) ==
              this->syntax().Tree.getTokenIndex(parameter))
            typeNode = child;
        }
      }
      semir::TypeId paramType = Module.VoidType;
      if (typeNode.isValid()) {
        Cursor typeCursor(this->syntax().Tokens,
                          this->syntax().Tree.getTokenIndex(typeNode),
                          this->syntax().Tree.getEndTokenIndex(typeNode));
        paramType = parseType(typeCursor);
      }
      std::string paramName;
      for (uint32_t i =
               this->syntax().Tree.getTokenIndex(parameter).getRawEncoding();
           i <=
           this->syntax().Tree.getEndTokenIndex(parameter).getRawEncoding();
           ++i) {
        if (this->syntax().Tokens.getToken(TokenIndex(i)).Kind ==
            TokenKind::LocalName)
          paramName =
              stripSigil(this->syntax().Tokens.getSpelling(TokenIndex(i)));
      }
      validateRuntimeType(paramType, cursor.getIndex());
      paramTypes.push_back(paramType);
      paramNames.push_back(paramName);
      paramAttrs.push_back(std::move(attrs));
    }
    cursor.advanceTo(TokenIndex(this->syntax()
                                    .Tree.getEndTokenIndex(parameterListNode)
                                    .getRawEncoding() +
                                1));
  } else if (expect(cursor, TokenKind::LParen, "(")) {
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
      validateRuntimeType(paramType, cursor.getIndex());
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
  function.DLLStorage = dllStorage;
  function.CC = cc;
  function.IsDeclaration = !isDefinition;
  function.IsExternal = !isDefinition;
  function.DsoLocal = dsoLocal;
  function.UnnamedAddr = headerUnnamedAddr;
  function.ReturnAttributes = std::move(returnAttrs);
  {
    SourceLocation sourceLocation = this->syntax().Tokens.getLocation(
        this->syntax().Tree.getTokenIndex(node));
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
      existing.DLLStorage = dllStorage;
      existing.CC = cc;
      existing.AddressSpace = 0;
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
    if (consumeAttributeNodes(stored.Attributes, isDefinition))
      continue;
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
    if (cursor.atKeyword("addrspace")) {
      cursor.advance();
      expect(cursor, TokenKind::LParen, "(");
      if (cursor.at(TokenKind::Integer)) {
        uint64_t value = 0;
        cursor.spelling().getAsInteger(10, value);
        stored.AddressSpace = static_cast<uint32_t>(value);
        cursor.advance();
      }
      expect(cursor, TokenKind::RParen, ")");
      continue;
    }
    if (cursor.atKeyword("section")) {
      cursor.advance();
      stored.Section = Module.Names.add(parseString(cursor));
      continue;
    }
    if (cursor.atKeyword("partition")) {
      cursor.advance();
      stored.Partition = Module.Names.add(parseString(cursor));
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
    if (cursor.atKeyword("unnamed_addr")) {
      stored.UnnamedAddr = 1;
      cursor.advance();
      continue;
    }
    if (cursor.atKeyword("local_unnamed_addr")) {
      stored.UnnamedAddr = 2;
      cursor.advance();
      continue;
    }
    if (cursor.atKeyword("dso_local")) {
      stored.DsoLocal = true;
      cursor.advance();
      continue;
    }
    if (cursor.atKeyword("dso_preemptable")) {
      stored.DsoLocal = false;
      cursor.advance();
      continue;
    }
    if (cursor.at(TokenKind::MetadataName)) {
      parseMetadataAttachment(cursor, stored.MetadataAttachments);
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

  if (stored.DLLStorage != semir::DLLStorageClass::Default) {
    if (linkage == semir::Linkage::Internal ||
        linkage == semir::Linkage::Private)
      error(DiagnosticID::err_invalid_instruction, nameIndex,
            {"local linkage cannot have a DLL storage class"});
    else if (stored.DLLStorage == semir::DLLStorageClass::Import &&
             isDefinition)
      error(DiagnosticID::err_invalid_instruction, nameIndex,
            {"dllimport requires a function declaration"});
  }
  validateTargetAttributeTargets(stored.ReturnAttributes, nameIndex);
  validateTargetAttributeTargets(stored.Attributes, nameIndex);
  for (const auto &parameterAttributes : stored.ParamAttributes)
    validateTargetAttributeTargets(parameterAttributes, nameIndex);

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
      info.BodyEnd = this->syntax().Tree.getEndTokenIndex(node);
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
        Module.HasCExports = true;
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
  getCImporter().addTargetExtensionAttributes(stored);
}

void Sema::Impl::applyDefaultAttributes(semir::Function &function,
                                        bool cImport) {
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
  function.MayUnwind = mayUnwind;
  function.NoDefaultAttributes = noDefaults;
  if (!function.IsDeclaration) {
    if (Options.OptLevel == "0") {
      add("optnone");
      add("noinline");
    } else if (Options.OptLevel == "s") {
      add("optsize");
    } else if (Options.OptLevel == "z") {
      add("minsize");
    }
  }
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
  if (Options.DefaultNoundef && !noDefaults &&
      (!function.IsDeclaration || cImport)) {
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
  semir::FunctionId savedFunction = CurrentFunction;
  CurrentFunction = info.ID;
  llvm::scope_exit restoreFunction([&] { CurrentFunction = savedFunction; });
  size_t savedConstScopes = LocalConstScopes.size();
  LocalConstScopes.push_back(ConstScope{});
  llvm::scope_exit restoreConstScopes(
      [&] { LocalConstScopes.resize(savedConstScopes); });
  evaluateFunctionConstants(info);

  // Add argument names before instructions.
  for (size_t i = 0; i != info.ParamNames.size(); ++i) {
    if (!info.ParamNames[i].empty() && i < function.Params.size())
      NamedValues[info.ParamNames[i]] = function.Params[i];
  }

  // Pre-register blocks so forward branches and phi nodes resolve.
  llvm::DenseSet<uint32_t> duplicateBlocks;
  llvm::StringMap<NodeId> firstBlockForLabel;
  for (NodeId child : this->syntax().Tree.children(item)) {
    if (this->syntax().Tree.getNodeKind(child) != NodeKind::BasicBlock)
      continue;
    TokenIndex labelIndex = this->syntax().Tree.getTokenIndex(child);
    std::string label =
        stripSigil(this->syntax().Tokens.getSpelling(labelIndex));
    auto inserted = firstBlockForLabel.try_emplace(label, child);
    if (!inserted.second) {
      error(DiagnosticID::err_duplicate_definition, labelIndex, {label});
      duplicateBlocks.insert(child.getRawEncoding());
      continue;
    }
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

  for (NodeId child : this->syntax().Tree.children(item)) {
    if (this->syntax().Tree.getNodeKind(child) != NodeKind::BasicBlock ||
        duplicateBlocks.contains(child.getRawEncoding()))
      continue;
    TokenIndex labelIndex = this->syntax().Tree.getTokenIndex(child);
    std::string label =
        stripSigil(this->syntax().Tokens.getSpelling(labelIndex));
    auto blockIt = NamedBlocks.find(label);
    if (blockIt == NamedBlocks.end())
      continue;
    semir::BlockId block = blockIt->second;
    bool sawTerminator = false;
    bool hasPendingProcMacro = false;
    for (NodeId instruction : this->syntax().Tree.children(child)) {
      if (!isInstructionEnabled(instruction))
        continue;
      if (sawTerminator) {
        error(DiagnosticID::err_terminator_not_last, instruction);
        continue;
      }
      TokenIndex instructionStart =
          this->syntax().Tree.getTokenIndex(instruction);
      llvm::StringRef instructionWord =
          this->syntax().Tokens.getSpelling(instructionStart);
      if (instructionWord == "const" || instructionWord == "static_assert")
        continue;
      if (this->syntax().Tokens.getToken(instructionStart).Kind ==
              TokenKind::GlobalName &&
          instructionStart.getRawEncoding() + 1 <
              this->syntax().Tokens.size() &&
          this->syntax()
                  .Tokens
                  .getToken(TokenIndex(instructionStart.getRawEncoding() + 1))
                  .Kind == TokenKind::Exclaim) {
        Cursor invocation(this->syntax().Tokens, instructionStart,
                          this->syntax().Tree.getEndTokenIndex(instruction));
        std::string macroName = stripSigil(invocation.spelling());
        PendingProcMacro pending;
        pending.Name = std::move(macroName);
        pending.Begin = instructionStart;
        pending.End = this->syntax().Tree.getEndTokenIndex(instruction);
        pending.Block = block;
        pending.Location = instructionStart;
        pending.InsertIndex = Module.Blocks.get(block).Insts.size();
        PendingProcMacros.push_back(std::move(pending));
        hasPendingProcMacro = true;
        continue;
      }
      parseInstruction(instruction, info, block);
      if (isTerminatorNode(instruction))
        sawTerminator = true;
    }
    if (!sawTerminator && !hasPendingProcMacro) {
      error(DiagnosticID::err_expected_terminator, child, {label});
    } else if (hasPendingProcMacro) {
      PendingBlockChecks.push_back({block, child});
    }
  }
}

void Sema::Impl::refreshTypeIndex() {
  const ParseTree &tree = this->syntax().Tree;
  if (TypeIndexTree != &tree) {
    TypeIndexTree = &tree;
    TypeIndexSize = 0;
    TypeNodesAt.clear();
  }
  for (size_t i = TypeIndexSize; i != tree.size(); ++i) {
    NodeId node(static_cast<uint32_t>(i));
    if (tree.getNodeKind(node) != NodeKind::Type)
      continue;
    TypeNodesAt[tree.getTokenIndex(node).getRawEncoding()].push_back(node);
  }
  TypeIndexSize = tree.size();
}

semir::TypeId Sema::Impl::parseType(Cursor &cursor, unsigned depth) {
  if (&cursor.getTokens() != &this->syntax().Tokens) {
    TypeParser parser(cursor.getTokens(), Module, *this);
    TokenIndex next;
    semir::TypeId type =
        parser.parse(cursor.getIndex(), cursor.getEnd(), next, depth);
    cursor.advanceTo(next);
    return type;
  }
  refreshTypeIndex();
  TokenIndex begin = cursor.getIndex();
  TokenIndex end = cursor.getEnd();
  auto found = TypeNodesAt.find(begin.getRawEncoding());
  if (found != TypeNodesAt.end()) {
    NodeId best;
    uint32_t bestEnd = 0;
    for (NodeId candidate : found->second) {
      TokenIndex candidateEnd = this->syntax().Tree.getEndTokenIndex(candidate);
      if (candidateEnd.getRawEncoding() > end.getRawEncoding())
        continue;
      if (!best.isValid() || candidateEnd.getRawEncoding() > bestEnd) {
        best = candidate;
        bestEnd = candidateEnd.getRawEncoding();
      }
    }
    if (best.isValid()) {
      semir::TypeId type = parseNodeType(best);
      cursor.advanceTo(TokenIndex(bestEnd + 1));
      return type;
    }
  }
  TypeParser parser(cursor.getTokens(), Module, *this);
  TokenIndex next;
  semir::TypeId type =
      parser.parse(cursor.getIndex(), cursor.getEnd(), next, depth);
  cursor.advanceTo(next);
  return type;
}

semir::TypeId Sema::Impl::lookupNamedType(llvm::StringRef name,
                                          TokenIndex location) {
  if (ImportedSymbols.contains(name))
    UsedImportedSymbols.insert(name);
  auto it = NamedTypes.find(name.str());
  if (it != NamedTypes.end())
    return it->second;
  auto dependency = TemplateDependencyTypes.find(name);
  if (dependency != TemplateDependencyTypes.end())
    return dependency->second;
  if (importTemplateDependencyType(name))
    return TemplateDependencyTypes[name];
  reportUnknownType(location, name);
  return semir::TypeId();
}

semir::TypeId Sema::Impl::lookupTypeBinding(llvm::StringRef name) {
  auto it = TypeBindings.find(name.str());
  return it == TypeBindings.end() ? semir::TypeId() : it->second;
}

bool Sema::Impl::lookupMetaInteger(llvm::StringRef name, uint64_t &value) {
  auto constant = getConstValue(name.str());
  if (!constant)
    return false;
  const semir::Constant &record = Module.Constants.get(*constant);
  if (record.Kind != semir::ConstantKind::Integer)
    return false;
  value = Module.Constants.getInteger(*constant).getZExtValue();
  return true;
}

void Sema::Impl::reportTypeError(DiagnosticID id, TokenIndex location,
                                 llvm::ArrayRef<std::string> args) {
  error(id, location, args);
}

semir::ConstantId Sema::Impl::parseIntegerConstant(semir::TypeId type,
                                                   llvm::StringRef spelling) {
  const semir::Type &typeRecord = Module.Types.get(type);
  unsigned bits = typeRecord.Kind == semir::TypeKind::Integer ||
                          typeRecord.Kind == semir::TypeKind::Byte
                      ? typeRecord.Data0
                      : 64;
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
  unsigned parseBits =
      std::max(bits + 1, static_cast<unsigned>(spelling.size() * 4 + 1));
  llvm::APInt magnitude(parseBits, spelling, radix);
  llvm::APInt signedLimit = llvm::APInt::getOneBitSet(parseBits, bits - 1);
  bool inRange =
      negative ? magnitude.ule(signedLimit) : magnitude.getActiveBits() <= bits;
  if (!inRange) {
    llvm::SmallString<32> valueText;
    magnitude.toString(valueText, 10, false);
    llvm::SmallVector<std::string, 2> rangeArgs;
    rangeArgs.push_back(valueText.str().str());
    rangeArgs.push_back(std::to_string(bits));
    error(DiagnosticID::err_integer_range, DiagnosticToken, rangeArgs);
  }
  llvm::APInt value =
      negative ? (-magnitude).trunc(bits) : magnitude.trunc(bits);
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
  const unsigned bits = llvm::APFloat::semanticsSizeInBits(semantics);

  llvm::StringRef text = spelling;
  bool negative = text.starts_with("-");
  if (negative || text.starts_with("+"))
    text = text.drop_front();
  auto invalid = [&](llvm::StringRef detail) {
    error(DiagnosticID::err_invalid_float, DiagnosticToken,
          {spelling.str() + " (" + detail.str() + ")"});
    return Module.Constants.addFloat(type, llvm::APFloat::getZero(semantics));
  };
  auto payloadValue = [&](llvm::StringRef payload,
                          bool signaling) -> std::optional<llvm::APFloat> {
    if (!payload.consume_front("0x") || payload.empty() ||
        !llvm::all_of(payload, [](char character) {
          return llvm::isHexDigit(character);
        }))
      return std::nullopt;
    unsigned width = std::max<unsigned>(1, payload.size() * 4);
    llvm::APInt pattern(width, payload, 16);
    pattern = pattern.zextOrTrunc(llvm::APFloat::semanticsPrecision(semantics));
    return signaling ? llvm::APFloat::getSNaN(semantics, negative, &pattern)
                     : llvm::APFloat::getQNaN(semantics, negative, &pattern);
  };

  if (text == "inf") {
    value = llvm::APFloat::getInf(semantics, negative);
  } else if (text == "qnan") {
    value = llvm::APFloat::getQNaN(semantics, negative);
  } else if (text.starts_with("nan(") || text.starts_with("snan(")) {
    bool signaling = text.starts_with("snan(");
    size_t open = text.find('(');
    size_t close = text.rfind(')');
    if (close == llvm::StringRef::npos || close != text.size() - 1 ||
        close <= open + 1)
      return invalid("malformed NaN payload");
    auto payload = payloadValue(text.slice(open + 1, close), signaling);
    if (!payload)
      return invalid("malformed NaN payload");
    value = *payload;
  } else if (text.starts_with("f0x")) {
    llvm::StringRef patternText = text.drop_front(3);
    if (patternText.empty() || patternText.size() * 4 != bits ||
        !llvm::all_of(patternText, [](char character) {
          return llvm::isHexDigit(character);
        }))
      return invalid("incorrect bit width");
    value = llvm::APFloat(semantics, llvm::APInt(bits, patternText, 16));
  } else if (text.starts_with("0x")) {
    llvm::StringRef patternText = text.drop_front(2);
    char prefix = patternText.empty() ? '\0' : patternText.front();
    if (prefix == 'K' || prefix == 'L' || prefix == 'M' || prefix == 'H' ||
        prefix == 'R') {
      patternText = patternText.drop_front();
      const llvm::fltSemantics *expected = &llvm::APFloat::IEEEdouble();
      switch (prefix) {
      case 'K':
        expected = &llvm::APFloat::x87DoubleExtended();
        break;
      case 'L':
        expected = &llvm::APFloat::IEEEquad();
        break;
      case 'M':
        expected = &llvm::APFloat::PPCDoubleDouble();
        break;
      case 'H':
        expected = &llvm::APFloat::IEEEhalf();
        break;
      case 'R':
        expected = &llvm::APFloat::BFloat();
        break;
      default:
        llvm_unreachable("unhandled floating-point prefix");
      }
      if (&semantics != expected ||
          patternText.size() * 4 !=
              llvm::APFloat::semanticsSizeInBits(*expected) ||
          !llvm::all_of(patternText, [](char character) {
            return llvm::isHexDigit(character);
          }))
        return invalid("incorrect bit width");
      value = llvm::APFloat(
          *expected, llvm::APInt(llvm::APFloat::semanticsSizeInBits(*expected),
                                 patternText, 16));
    } else {
      if (patternText.empty() || patternText.size() > 16 ||
          !llvm::all_of(patternText, [](char character) {
            return llvm::isHexDigit(character);
          }))
        return invalid("malformed hexadecimal constant");
      llvm::APFloat parsed(llvm::APFloat::IEEEdouble(),
                           llvm::APInt(64, patternText, 16));
      if (&semantics != &llvm::APFloat::IEEEdouble()) {
        bool ignored = false;
        parsed.convert(semantics, llvm::APFloat::rmNearestTiesToEven, &ignored);
      }
      value = parsed;
    }
  } else {
    llvm::Expected<llvm::APFloat::opStatus> status =
        value.convertFromString(spelling, llvm::APFloat::rmNearestTiesToEven);
    if (!status) {
      error(DiagnosticID::err_invalid_float, DiagnosticToken, {spelling.str()});
      llvm::consumeError(status.takeError());
      value = llvm::APFloat::getZero(semantics);
    } else if (*status & llvm::APFloat::opOverflow) {
      return invalid("overflow");
    } else if ((*status & llvm::APFloat::opUnderflow) && value.isZero()) {
      return invalid("underflow");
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

semir::TypeId Sema::Impl::parseNodeType(NodeId node) {
  if (!node.isValid())
    return Module.VoidType;
  const ParseTree &tree = this->syntax().Tree;
  const TokenizedBuffer &tokens = this->syntax().Tokens;
  uint16_t flags = tree.getNode(node).Flags;
  TypeNodeKind kind = static_cast<TypeNodeKind>(flags & 0xff);
  auto tokenCount = [&](NodeId countNode, uint64_t &count) -> bool {
    if (!countNode.isValid())
      return false;
    TokenIndex begin = tree.getTokenIndex(countNode);
    TokenIndex end = tree.getEndTokenIndex(countNode);
    if (tokens.getToken(begin).Kind == TokenKind::MetaName) {
      std::string name = stripSigil(tokens.getSpelling(begin));
      auto constant = getConstValue(name);
      if (!constant)
        return false;
      const semir::Constant &record = Module.Constants.get(*constant);
      if (record.Kind != semir::ConstantKind::Integer)
        return false;
      count = Module.Constants.getInteger(*constant).getZExtValue();
      return true;
    }
    std::string text;
    for (uint32_t i = begin.getRawEncoding(); i <= end.getRawEncoding(); ++i)
      text += tokens.getSpelling(TokenIndex(i)).str();
    return !llvm::StringRef(text).getAsInteger(10, count);
  };
  if (kind == TypeNodeKind::Array) {
    NodeId countNode;
    NodeId elementNode;
    for (NodeId child : tree.children(node)) {
      if (tree.getNodeKind(child) != NodeKind::Type) {
        if (tree.getNodeKind(child) == NodeKind::Constant &&
            !countNode.isValid())
          countNode = child;
        continue;
      }
      elementNode = child;
    }
    uint64_t count = 0;
    (void)tokenCount(countNode, count);
    return Module.Types.addArray(parseNodeType(elementNode), count);
  }
  if (kind == TypeNodeKind::Vector) {
    NodeId elementNode;
    for (NodeId child : tree.children(node))
      if (tree.getNodeKind(child) == NodeKind::Type)
        elementNode = child;
    TokenIndex begin = tree.getTokenIndex(node);
    TokenIndex end = tree.getEndTokenIndex(node);
    uint64_t count = 0;
    bool scalable = (flags & 0x100) != 0;
    for (uint32_t i = begin.getRawEncoding(); i <= end.getRawEncoding(); ++i) {
      TokenIndex index(i);
      if (tokens.getToken(index).Kind == TokenKind::Integer)
        tokens.getSpelling(index).getAsInteger(10, count);
      if (tokens.getToken(index).Kind == TokenKind::Greater)
        break;
    }
    return Module.Types.addVector(parseNodeType(elementNode), count, scalable);
  }
  if (kind == TypeNodeKind::Struct) {
    llvm::SmallVector<semir::TypeId, 0> fields;
    for (NodeId child : tree.children(node)) {
      if (tree.getNodeKind(child) == NodeKind::Type)
        fields.push_back(parseNodeType(child));
      else if (tree.getNodeKind(child) == NodeKind::TypeList)
        for (NodeId field : tree.children(child))
          if (tree.getNodeKind(field) == NodeKind::Type)
            fields.push_back(parseNodeType(field));
    }
    bool packed =
        (flags & 0x100) != 0 ||
        (tokens.getToken(tree.getTokenIndex(node)).Kind == TokenKind::Less);
    return Module.Types.addStruct(fields, packed, semir::NameId());
  }
  if (kind == TypeNodeKind::Function) {
    semir::TypeId result = Module.VoidType;
    llvm::SmallVector<semir::TypeId, 0> params;
    bool sawResult = false;
    auto addParameter = [&](NodeId child) {
      semir::TypeId type = parseNodeType(child);
      if (!sawResult) {
        result = type;
        sawResult = true;
      } else {
        params.push_back(type);
      }
    };
    for (NodeId child : tree.children(node)) {
      if (tree.getNodeKind(child) == NodeKind::Type)
        addParameter(child);
      else if (tree.getNodeKind(child) == NodeKind::TypeList)
        for (NodeId parameter : tree.children(child))
          if (tree.getNodeKind(parameter) == NodeKind::Type)
            addParameter(parameter);
    }
    bool varArg = false;
    for (uint32_t i = tree.getTokenIndex(node).getRawEncoding();
         i <= tree.getEndTokenIndex(node).getRawEncoding(); ++i)
      if (tokens.getToken(TokenIndex(i)).Kind == TokenKind::Ellipsis)
        varArg = true;
    return Module.Types.addFunction(result, params, varArg);
  }
  TypeParser parser(tokens, Module, *this);
  TokenIndex next;
  return parser.parse(tree.getTokenIndex(node), tree.getEndTokenIndex(node),
                      next);
}

semir::ConstantId Sema::Impl::lowerConstant(NodeId node, semir::TypeId type,
                                            unsigned depth) {
  if (!node.isValid())
    return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
  if (depth > 256) {
    error(DiagnosticID::err_unsupported,
          this->syntax().Tree.getTokenIndex(node),
          {"constant nesting is too deep"});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
  }
  const ParseTree &tree = this->syntax().Tree;
  const TokenizedBuffer &tokens = this->syntax().Tokens;
  TokenIndex start = tree.getTokenIndex(node);
  TokenIndex end = tree.getEndTokenIndex(node);
  uint16_t flags = tree.getNode(node).Flags;
  DiagnosticToken = start;
  if (flags == static_cast<uint16_t>(ConstantNodeKind::Aggregate)) {
    TokenKind opener = tokens.getToken(start).Kind;
    bool packed = false;
    if (opener == TokenKind::Less &&
        start.getRawEncoding() + 1 <= end.getRawEncoding() &&
        tokens.getToken(TokenIndex(start.getRawEncoding() + 1)).Kind ==
            TokenKind::LBrace) {
      packed = true;
      opener = TokenKind::LBrace;
    }
    llvm::SmallVector<semir::TypeId, 0> elementTypes;
    if (Module.Types.get(type).Kind == semir::TypeKind::Array ||
        Module.Types.get(type).Kind == semir::TypeKind::Vector) {
      semir::TypeId element(Module.Types.get(type).Data0);
      uint64_t count = Module.Types.get(type).Data1;
      for (uint64_t i = 0; i != count; ++i)
        elementTypes.push_back(element);
    } else if (Module.Types.get(type).Kind == semir::TypeKind::Struct) {
      const semir::Type &record = Module.Types.get(type);
      llvm::ArrayRef<semir::TypeId> fields =
          Module.Types.getTypeList(record.Data0, record.Data1);
      elementTypes.append(fields.begin(), fields.end());
    }
    llvm::SmallVector<semir::ConstantId, 0> elements;
    semir::TypeId lastType;
    size_t index = 0;
    for (NodeId child : tree.children(node)) {
      if (tree.getNodeKind(child) == NodeKind::Type) {
        lastType = parseNodeType(child);
        continue;
      }
      semir::TypeId elementType = lastType;
      if (!elementType.isValid())
        elementType =
            index < elementTypes.size() ? elementTypes[index] : Module.VoidType;
      elements.push_back(lowerConstant(child, elementType, depth + 1));
      lastType = semir::TypeId();
      ++index;
    }
    semir::TypeId resultType = type;
    if (Module.Types.get(type).Kind != semir::TypeKind::Array &&
        Module.Types.get(type).Kind != semir::TypeKind::Vector &&
        Module.Types.get(type).Kind != semir::TypeKind::Struct) {
      if (opener == TokenKind::LBracket) {
        semir::TypeId element = elements.empty()
                                    ? Module.Types.addInteger(32)
                                    : Module.Constants.get(elements[0]).Type;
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
    return Module.Constants.addAggregate(kind, resultType, elements);
  }
  if (flags == static_cast<uint16_t>(ConstantNodeKind::Expression) ||
      flags == static_cast<uint16_t>(ConstantNodeKind::ExpressionInRange)) {
    bool hasRange =
        flags == static_cast<uint16_t>(ConstantNodeKind::ExpressionInRange);
    std::string opcodeText = tokens.getSpelling(start).str();
    for (uint32_t i = start.getRawEncoding() + 1; i <= end.getRawEncoding();
         ++i) {
      TokenIndex index(i);
      TokenKind kind = tokens.getToken(index).Kind;
      if (kind == TokenKind::LParen)
        break;
      opcodeText += " ";
      opcodeText += tokens.getSpelling(index).str();
    }
    llvm::StringRef opcodeName = llvm::StringRef(opcodeText).split(' ').first;
    semir::Opcode opcode = parseOpcode(opcodeName);
    bool supported =
        llvm::StringSwitch<bool>(opcodeName)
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
    if (!supported) {
      error(DiagnosticID::err_unsupported_construct, start,
            {"constant expression '" + opcodeName.str() + "'"});
      return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
    }
    llvm::SmallVector<semir::ConstantId, 0> operands;
    semir::TypeId lastType;
    semir::TypeId sourceType;
    unsigned predicate = 0;
    uint64_t rangeStart = 0;
    uint64_t rangeEnd = 0;
    if (hasRange) {
      bool first = true;
      for (NodeId child : tree.children(node)) {
        if (tree.getNodeKind(child) == NodeKind::Type)
          continue;
        if (!first)
          break;
        semir::TypeId i64 = Module.Types.addInteger(64);
        semir::ConstantId startValue = lowerConstant(child, i64, depth + 1);
        rangeStart = Module.Constants.getInteger(startValue).getZExtValue();
        first = false;
      }
      // The end constant is the second non-type child.
      size_t seen = 0;
      for (NodeId child : tree.children(node)) {
        if (tree.getNodeKind(child) == NodeKind::Type)
          continue;
        ++seen;
        if (seen != 2)
          continue;
        semir::TypeId i64 = Module.Types.addInteger(64);
        semir::ConstantId endValue = lowerConstant(child, i64, depth + 1);
        rangeEnd = Module.Constants.getInteger(endValue).getZExtValue();
        break;
      }
    }
    if (opcode == semir::Opcode::GetElementPtr) {
      llvm::StringRef rest =
          llvm::StringRef(opcodeText).drop_front(opcodeName.size()).trim();
      while (!rest.empty()) {
        llvm::StringRef word = rest.split(' ').first;
        rest = rest.drop_front(word.size()).trim();
        if (word == "inbounds")
          predicate |= 1;
        else if (word == "nuw")
          predicate |= 2;
        else if (word == "nusw")
          predicate |= 4;
      }
    } else if (opcode == semir::Opcode::Add || opcode == semir::Opcode::Sub) {
      llvm::StringRef rest =
          llvm::StringRef(opcodeText).drop_front(opcodeName.size()).trim();
      while (!rest.empty()) {
        llvm::StringRef word = rest.split(' ').first;
        rest = rest.drop_front(word.size()).trim();
        if (word == "nuw")
          predicate |= 1;
        else if (word == "nsw")
          predicate |= 2;
      }
    } else if (opcode == semir::Opcode::ICmp || opcode == semir::Opcode::FCmp) {
      llvm::StringRef rest =
          llvm::StringRef(opcodeText).drop_front(opcodeName.size()).trim();
      if (!rest.empty()) {
        llvm::StringRef word = rest.split(' ').first;
        predicate =
            opcode == semir::Opcode::ICmp
                ? static_cast<unsigned>(llvm::StringSwitch<unsigned>(word)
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
                : static_cast<unsigned>(llvm::StringSwitch<unsigned>(word)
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
    size_t skippedRangeConstants = hasRange ? 2 : 0;
    for (NodeId child : tree.children(node)) {
      if (tree.getNodeKind(child) == NodeKind::Type) {
        lastType = parseNodeType(child);
        if (!sourceType.isValid())
          sourceType = lastType;
        continue;
      }
      if (skippedRangeConstants != 0) {
        --skippedRangeConstants;
        continue;
      }
      semir::TypeId operandType =
          lastType.isValid() ? lastType : Module.VoidType;
      operands.push_back(lowerConstant(child, operandType, depth + 1));
      lastType = semir::TypeId();
    }
    if (opcodeName == "splat") {
      if (operands.size() != 1)
        return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
      return Module.Constants.addAggregate(semir::ConstantKind::Splat, type,
                                           operands);
    }
    semir::ConstantId result =
        Module.Constants.addExpr(type, static_cast<unsigned>(opcode), operands);
    Module.Constants.get(result).Data3 = sourceType.getRawEncoding();
    Module.Constants.get(result).Data4 = predicate;
    if (hasRange) {
      Module.Constants.get(result).HasRange = true;
      Module.Constants.get(result).RangeStart = rangeStart;
      Module.Constants.get(result).RangeEnd = rangeEnd;
    }
    return result;
  }

  TokenKind kind = tokens.getToken(start).Kind;
  if (kind == TokenKind::MetaName) {
    std::string name = stripSigil(tokens.getSpelling(start));
    if (auto value = getConstValue(name))
      return *value;
    error(DiagnosticID::err_unknown_symbol, start, {name});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
  }
  if (kind == TokenKind::Minus || kind == TokenKind::Plus ||
      kind == TokenKind::Integer) {
    std::string spelling;
    for (uint32_t i = start.getRawEncoding(); i <= end.getRawEncoding(); ++i)
      spelling += tokens.getSpelling(TokenIndex(i)).str();
    if (Module.Types.get(type).Kind == semir::TypeKind::Float)
      return parseFloatConstant(type, spelling);
    return parseIntegerConstant(type, spelling);
  }
  if (kind == TokenKind::Float)
    return parseFloatConstant(type, tokens.getSpelling(start));
  if (kind == TokenKind::CString || kind == TokenKind::String) {
    std::string value = unquote(tokens.getSpelling(start));
    semir::TypeId stringType = type;
    const semir::Type &expected = Module.Types.get(type);
    bool stringMetaType =
        expected.Kind == semir::TypeKind::TargetExt &&
        Module.Names.get(semir::NameId(expected.Data0)) == "str";
    if (!stringMetaType && expected.Kind != semir::TypeKind::Array) {
      semir::TypeId i8 = Module.Types.addInteger(8);
      stringType = Module.Types.addArray(i8, value.size() + 1);
    }
    return Module.Constants.addString(stringType, value);
  }
  if (kind == TokenKind::GlobalName) {
    std::string name = stripSigil(tokens.getSpelling(start));
    if (ImportedSymbols.contains(name))
      UsedImportedSymbols.insert(name);
    auto fit = FunctionNames.find(name);
    if (fit != FunctionNames.end())
      return Module.Constants.addFunction(type, fit->second);
    auto git = GlobalNames.find(name);
    if (git != GlobalNames.end())
      return Module.Constants.addGlobal(type, git->second);
    auto ait = AliasIds.find(name);
    if (ait != AliasIds.end()) {
      semir::ConstantId constant =
          Module.Constants.addSimple(semir::ConstantKind::Alias, type);
      Module.Constants.get(constant).Data0 = ait->second.getRawEncoding();
      return constant;
    }
    if (CImporterState && CImporterState->isSkippedMacro(name))
      error(DiagnosticID::err_c_abi, start,
            {"function-like C macro '" + name +
             "' cannot be imported; write a wrapper function"});
    else
      error(DiagnosticID::err_unknown_symbol, start, {name});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
  }
  llvm::StringRef spelling = tokens.getSpelling(start);
  if (spelling == "zeroinitializer")
    return Module.Constants.addSimple(semir::ConstantKind::Zero, type);
  if (spelling == "undef")
    return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
  if (spelling == "poison")
    return Module.Constants.addSimple(semir::ConstantKind::Poison, type);
  if (spelling == "none" &&
      Module.Types.get(type).Kind == semir::TypeKind::Token)
    return Module.Constants.addSimple(semir::ConstantKind::TokenNone, type);
  if (spelling == "null")
    return Module.Constants.addSimple(semir::ConstantKind::Null, type);
  if (spelling == "true" || spelling == "false") {
    llvm::APInt value(Module.Types.get(type).Kind == semir::TypeKind::Integer ||
                              Module.Types.get(type).Kind ==
                                  semir::TypeKind::Byte
                          ? Module.Types.get(type).Data0
                          : 1,
                      spelling == "true" ? 1 : 0);
    return Module.Constants.addInteger(type, value);
  }
  if (spelling == "blockaddress") {
    Cursor cursor(tokens, start, end);
    cursor.advance();
    cursor.consume(TokenKind::LParen);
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
    semir::ConstantId result =
        Module.Constants.addExpr(type, 0, llvm::ArrayRef<semir::ConstantId>());
    semir::Constant &stored = Module.Constants.get(result);
    stored.Kind = semir::ConstantKind::BlockAddress;
    stored.Data0 = Module.Names.add(functionName).getRawEncoding();
    stored.Data1 = Module.Names.add(blockName).getRawEncoding();
    return result;
  }
  error(DiagnosticID::err_invalid_constant, start,
        {"unexpected token '" + spelling.str() + "'"});
  return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
}

bool Sema::Impl::parseMetadataAttachment(
    Cursor &cursor,
    llvm::SmallVectorImpl<semir::MetadataAttachment> &attachments) {
  if (!cursor.at(TokenKind::MetadataName))
    return false;
  std::string kind = cursor.spelling().str();
  if (kind.empty() || kind.front() != '!')
    return false;
  cursor.advance();
  if (cursor.atEnd())
    return false;
  semir::MetadataId metadata = parseMetadataOperand(cursor);
  attachments.push_back(
      {metadata, Module.Names.add(llvm::StringRef(kind).drop_front())});
  return true;
}

semir::MetadataId Sema::Impl::parseMetadataOperand(Cursor &cursor,
                                                   unsigned depth) {
  if (depth > 256) {
    error(DiagnosticID::err_unsupported, cursor.getIndex(),
          {"metadata nesting is too deep"});
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Null;
    return Module.Metadata.add(node);
  }
  if (cursor.at(TokenKind::MetadataName)) {
    std::string name = cursor.spelling().str();
    TokenIndex location = cursor.getIndex();
    cursor.advance();
    if (cursor.at(TokenKind::LParen)) {
      llvm::StringRef base = llvm::StringRef(name).drop_front();
      if (base == "DIExpression") {
        semir::Metadata node;
        node.Kind = semir::MetadataKind::DIExpression;
        cursor.advance();
        while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
          if (cursor.at(TokenKind::Identifier)) {
            unsigned operation =
                llvm::dwarf::getOperationEncoding(cursor.spelling());
            if (operation == 0)
              error(DiagnosticID::err_unsupported_construct, cursor.getIndex(),
                    {"DIExpression operand '" + cursor.spelling().str() + "'"});
            else
              node.IntOperands.push_back(operation);
            cursor.advance();
          } else if (cursor.at(TokenKind::Integer)) {
            uint64_t value = 0;
            cursor.spelling().getAsInteger(0, value);
            node.IntOperands.push_back(value);
            cursor.advance();
          } else {
            cursor.advance();
          }
          if (!cursor.consume(TokenKind::Comma))
            break;
        }
        cursor.consume(TokenKind::RParen);
        return Module.Metadata.add(node);
      }
      unsigned nesting = 0;
      do {
        if (cursor.at(TokenKind::LParen))
          ++nesting;
        else if (cursor.at(TokenKind::RParen))
          --nesting;
        cursor.advance();
      } while (!cursor.atEnd() && nesting != 0);
    }
    auto found = MetadataDefs.find(name);
    if (found != MetadataDefs.end())
      return found->second;
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Node;
    node.Name = Module.Names.add(llvm::StringRef(name).drop_front());
    (void)location;
    return Module.Metadata.add(node);
  }
  if (cursor.at(TokenKind::Exclaim) &&
      cursor.peek(1).Kind == TokenKind::String) {
    cursor.advance();
    semir::Metadata node;
    node.Kind = semir::MetadataKind::String;
    node.Name = Module.Names.add(unquote(cursor.spelling()));
    cursor.advance();
    return Module.Metadata.add(node);
  }
  if (cursor.at(TokenKind::Exclaim) &&
      cursor.peek(1).Kind == TokenKind::LBrace) {
    cursor.advance(2);
    llvm::SmallVector<semir::MetadataId, 0> operands;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
      operands.push_back(parseMetadataOperand(cursor, depth + 1));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    cursor.consume(TokenKind::RBrace);
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Node;
    node.Operands.append(operands.begin(), operands.end());
    return Module.Metadata.add(node);
  }
  if (cursor.at(TokenKind::LocalName)) {
    TokenIndex location = cursor.getIndex();
    std::string name = stripSigil(cursor.spelling());
    cursor.advance();
    semir::ValueId value = lookupValue(name, location, semir::TypeId());
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Value;
    node.Data0 = value.getRawEncoding();
    return Module.Metadata.add(node);
  }
  if (cursor.at(TokenKind::GlobalName)) {
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Global;
    llvm::StringRef name = cursor.spelling();
    if (name.starts_with("@"))
      name = name.drop_front();
    node.Name = Module.Names.add(name);
    cursor.advance();
    return Module.Metadata.add(node);
  }
  if (cursor.at(TokenKind::String)) {
    semir::Metadata node;
    node.Kind = semir::MetadataKind::String;
    node.Name = Module.Names.add(unquote(cursor.spelling()));
    cursor.advance();
    return Module.Metadata.add(node);
  }
  if (cursor.atKeyword("null") || cursor.atKeyword("none")) {
    cursor.advance();
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Null;
    return Module.Metadata.add(node);
  }
  if (cursor.atKeyword("true") || cursor.atKeyword("false")) {
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Integer;
    node.Data0 = 1;
    node.IntValue = cursor.atKeyword("true") ? 1 : 0;
    cursor.advance();
    return Module.Metadata.add(node);
  }
  if (cursor.at(TokenKind::Identifier) && isTypeKeyword(cursor.spelling()) &&
      !isIntegerTypeName(cursor.spelling())) {
    semir::TypeId type = parseType(cursor, depth + 1);
    if (cursor.at(TokenKind::LocalName)) {
      TokenIndex location = cursor.getIndex();
      std::string name = stripSigil(cursor.spelling());
      cursor.advance();
      semir::ValueId value = lookupValue(name, location, type);
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Value;
      node.Data0 = value.getRawEncoding();
      return Module.Metadata.add(node);
    }
    if (cursor.at(TokenKind::GlobalName)) {
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Global;
      llvm::StringRef name = cursor.spelling();
      if (name.starts_with("@"))
        name = name.drop_front();
      node.Name = Module.Names.add(name);
      cursor.advance();
      return Module.Metadata.add(node);
    }
  }
  if (cursor.at(TokenKind::Identifier) &&
      isIntegerTypeName(cursor.spelling())) {
    unsigned width = 32;
    cursor.spelling().drop_front().getAsInteger(10, width);
    cursor.advance();
    if (cursor.at(TokenKind::LocalName)) {
      TokenIndex location = cursor.getIndex();
      std::string name = stripSigil(cursor.spelling());
      cursor.advance();
      semir::ValueId value = lookupValue(name, location, semir::TypeId());
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Value;
      node.Data0 = value.getRawEncoding();
      return Module.Metadata.add(node);
    }
    if (cursor.at(TokenKind::GlobalName)) {
      semir::Metadata node;
      node.Kind = semir::MetadataKind::Global;
      llvm::StringRef name = cursor.spelling();
      if (name.starts_with("@"))
        name = name.drop_front();
      node.Name = Module.Names.add(name);
      cursor.advance();
      return Module.Metadata.add(node);
    }
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Integer;
    node.Data0 = width;
    if (cursor.at(TokenKind::Integer)) {
      cursor.spelling().getAsInteger(0, node.IntValue);
      cursor.advance();
    }
    return Module.Metadata.add(node);
  }
  if (cursor.at(TokenKind::Identifier) && isFloatTypeName(cursor.spelling())) {
    semir::FloatKind kind = getFloatKind(cursor.spelling());
    cursor.advance();
    semir::Metadata node;
    node.Kind = semir::MetadataKind::Float;
    node.Data0 = static_cast<uint32_t>(kind);
    if (cursor.at(TokenKind::Float)) {
      const llvm::fltSemantics &semantics = getFloatSemantics(kind);
      llvm::APFloat value(semantics);
      llvm::Expected<llvm::APFloat::opStatus> status = value.convertFromString(
          cursor.spelling(), llvm::APFloat::rmNearestTiesToEven);
      if (status)
        node.IntValue = value.bitcastToAPInt().getZExtValue();
      else
        llvm::consumeError(status.takeError());
      cursor.advance();
    }
    return Module.Metadata.add(node);
  }
  cursor.advance();
  semir::Metadata node;
  node.Kind = semir::MetadataKind::Null;
  return Module.Metadata.add(node);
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

std::string Sema::Impl::typeSpelling(semir::TypeId type) const {
  if (!type.isValid())
    return "<invalid>";
  const semir::Type &record = Module.Types.get(type);
  auto element = [&](uint32_t raw) { return typeSpelling(semir::TypeId(raw)); };
  switch (record.Kind) {
  case semir::TypeKind::Void:
    return "void";
  case semir::TypeKind::Integer:
  case semir::TypeKind::Byte:
    return "i" + std::to_string(record.Data0);
  case semir::TypeKind::Float: {
    static constexpr const char *Names[] = {
        "half", "bfloat", "float", "double", "x86_fp80", "fp128", "ppc_fp128"};
    unsigned kind = record.Data0;
    return kind < 7 ? Names[kind] : "float";
  }
  case semir::TypeKind::Pointer:
    return "ptr";
  case semir::TypeKind::Array:
    return "[" + std::to_string(record.Data1) + " x " + element(record.Data0) +
           "]";
  case semir::TypeKind::Vector:
    return "<" + std::to_string(record.Data1) + " x " + element(record.Data0) +
           ">";
  case semir::TypeKind::Struct: {
    if ((record.Flags & 2) != 0)
      return "opaque";
    std::string text = (record.Flags & 1) != 0 ? "<{" : "{";
    llvm::ArrayRef<semir::TypeId> fields =
        Module.Types.getTypeList(record.Data0, record.Data1);
    for (size_t i = 0; i != fields.size(); ++i) {
      if (i != 0)
        text += ", ";
      text += typeSpelling(fields[i]);
    }
    text += (record.Flags & 1) != 0 ? "}>" : "}";
    return text;
  }
  case semir::TypeKind::Function: {
    std::string text = typeSpelling(semir::TypeId(record.Data0)) + " (";
    llvm::ArrayRef<semir::TypeId> params =
        Module.Types.getTypeList(record.Data1, record.Data2);
    for (size_t i = 0; i != params.size(); ++i) {
      if (i != 0)
        text += ", ";
      text += typeSpelling(params[i]);
    }
    if ((record.Flags & 1) != 0) {
      if (!params.empty())
        text += ", ";
      text += "...";
    }
    text += ")";
    return text;
  }
  case semir::TypeKind::Label:
    return "label";
  case semir::TypeKind::Token:
    return "token";
  case semir::TypeKind::Metadata:
    return "metadata";
  case semir::TypeKind::TargetExt:
    return Module.Names.get(semir::NameId(record.Data0)).str();
  case semir::TypeKind::X86AMX:
    return "x86_amx";
  }
  return "<type>";
}

void Sema::Impl::resolveDeferredLocal(semir::FunctionId function,
                                      llvm::StringRef name,
                                      semir::ValueId definition) {
  auto functionIt = DeferredLocalUses.find(function.getRawEncoding());
  if (functionIt == DeferredLocalUses.end())
    return;
  auto useIt = functionIt->second.find(name);
  if (useIt == functionIt->second.end())
    return;
  const semir::Value &defined = Module.Values.get(definition);
  for (const DeferredLocalUse &use : useIt->second) {
    semir::Value &placeholder = Module.Values.get(use.Placeholder);
    if (!sameType(placeholder.Type, defined.Type)) {
      error(DiagnosticID::err_type_mismatch, use.Location,
            {typeSpelling(placeholder.Type), typeSpelling(defined.Type)});
      continue;
    }
    placeholder.Kind = defined.Kind;
    placeholder.Data = defined.Data;
  }
  functionIt->second.erase(useIt);
  if (functionIt->second.empty())
    DeferredLocalUses.erase(functionIt);
}

void Sema::Impl::reportUnresolvedDeferredLocals() {
  for (auto &function : DeferredLocalUses)
    for (auto &entry : function.second)
      for (const DeferredLocalUse &use : entry.second)
        error(DiagnosticID::err_unknown_symbol, use.Location,
              {entry.getKey().str()});
  DeferredLocalUses.clear();
}

semir::ValueId Sema::Impl::lookupValue(llvm::StringRef name, TokenIndex index,
                                       semir::TypeId expected) {
  auto it = NamedValues.find(name);
  if (it != NamedValues.end())
    return it->second;
  auto blockIt = NamedBlocks.find(name);
  if (blockIt != NamedBlocks.end())
    return makeBlockValue(blockIt->second);
  if (CurrentFunction.isValid() && expected.isValid()) {
    // A phi value may be defined by a later block in the same function.
    // Record the use and patch the placeholder when the definition appears.
    semir::ValueId placeholder = makeConstantValue(
        expected,
        Module.Constants.addSimple(semir::ConstantKind::Undef, expected));
    DeferredLocalUses[CurrentFunction.getRawEncoding()][name].push_back(
        DeferredLocalUse{placeholder, index});
    return placeholder;
  }
  if (CImporterState && CImporterState->isSkippedMacro(name))
    error(DiagnosticID::err_c_abi, index,
          {"function-like C macro '" + name.str() +
           "' cannot be imported; write a wrapper function"});
  else
    error(DiagnosticID::err_unknown_symbol, index, {name.str()});
  return makeConstantValue(expected, Module.Constants.addSimple(
                                         semir::ConstantKind::Undef, expected));
}

semir::ValueId Sema::Impl::lookupGlobal(llvm::StringRef name, TokenIndex index,
                                        semir::TypeId expected) {
  auto markUsed = [&] {
    if (ImportedSymbols.contains(name))
      UsedImportedSymbols.insert(name);
  };
  auto fit = FunctionNames.find(name);
  if (fit != FunctionNames.end()) {
    markUsed();
    semir::Function &function = Module.Functions[fit->second.getRawEncoding()];
    return makeConstantValue(function.Type, Module.Constants.addFunction(
                                                function.Type, fit->second));
  }
  auto git = GlobalNames.find(name);
  if (git != GlobalNames.end()) {
    markUsed();
    semir::Global &global = Module.Globals[git->second.getRawEncoding()];
    return makeConstantValue(
        global.Type, Module.Constants.addGlobal(global.Type, git->second));
  }
  auto ait = AliasIds.find(name);
  if (ait != AliasIds.end()) {
    markUsed();
    semir::Alias &alias = Module.Aliases[ait->second.getRawEncoding()];
    semir::ConstantId constant =
        Module.Constants.addSimple(semir::ConstantKind::Alias, alias.Type);
    Module.Constants.get(constant).Data0 = ait->second.getRawEncoding();
    return makeConstantValue(alias.Type, constant);
  }
  if (CImporterState && CImporterState->isSkippedMacro(name))
    error(DiagnosticID::err_c_abi, index,
          {"function-like C macro '" + name.str() +
           "' cannot be imported; write a wrapper function"});
  else
    error(DiagnosticID::err_unknown_symbol, index, {name.str()});
  return makeConstantValue(expected, Module.Constants.addSimple(
                                         semir::ConstantKind::Undef, expected));
}

semir::ConstantId Sema::Impl::parseTemplateReference(semir::TypeId expected,
                                                     Cursor &cursor,
                                                     unsigned depth) {
  TokenIndex nameIndex = cursor.getIndex();
  std::string name = stripSigil(cursor.spelling());
  cursor.advance();
  llvm::SmallVector<semir::TypeId, 0> typeArgs;
  llvm::SmallVector<semir::ConstantId, 0> valueArgs;
  if (!cursor.consume(TokenKind::Less)) {
    error(DiagnosticID::err_expected_token, cursor.getIndex(), {"<", name});
    return Module.Constants.addSimple(semir::ConstantKind::Undef, expected);
  }
  size_t parameterIndex = 0;
  while (templateParamIsType(name, parameterIndex) ||
         templateParamType(name, parameterIndex).isValid()) {
    if (templateParamIsType(name, parameterIndex)) {
      typeArgs.push_back(parseType(cursor, depth));
    } else {
      semir::TypeId valueType = templateParamType(name, parameterIndex);
      if (!valueType.isValid())
        valueType = Module.Types.addInteger(64);
      if (Module.Types.get(valueType).Kind == semir::TypeKind::Integer) {
        TokenIndex next;
        valueArgs.push_back(parseTemplateIntExpression(
            valueType, cursor.getIndex(), cursor.getEnd(), next));
        cursor.advanceTo(next);
      } else {
        valueArgs.push_back(parseConstant(valueType, cursor, depth));
      }
    }
    ++parameterIndex;
    if (!cursor.consume(TokenKind::Comma))
      break;
  }
  if (!cursor.consume(TokenKind::Greater)) {
    error(DiagnosticID::err_template_too_many_args, nameIndex, {name});
    unsigned nesting = 0;
    while (!cursor.atEnd()) {
      if (cursor.at(TokenKind::Less))
        ++nesting;
      else if (cursor.at(TokenKind::Greater)) {
        if (nesting == 0) {
          cursor.advance();
          break;
        }
        --nesting;
      }
      cursor.advance();
    }
  }
  semir::FunctionId function =
      instantiateTemplate(name, typeArgs, valueArgs, nameIndex);
  if (!function.isValid())
    return Module.Constants.addSimple(semir::ConstantKind::Undef, expected);
  semir::Function &instantiated = Module.Functions[function.getRawEncoding()];
  semir::TypeId constantType =
      expected.isValid() ? expected : instantiated.Type;
  return Module.Constants.addFunction(constantType, function);
}

semir::ConstantId Sema::Impl::parseConstant(semir::TypeId type, Cursor &cursor,
                                            unsigned depth) {
  if (cursor.at(TokenKind::GlobalName) &&
      cursor.peek(1).Kind == TokenKind::Less &&
      hasTemplate(stripSigil(cursor.spelling())))
    return parseTemplateReference(type, cursor, depth);
  TokenIndex next;
  NodeId node = parseConstantNode(this->syntax().Tree, this->syntax().Tokens,
                                  cursor.getIndex(), cursor.getEnd(), next);
  if (!node.isValid()) {
    error(DiagnosticID::err_unexpected_eof, cursor.getIndex());
    return Module.Constants.addSimple(semir::ConstantKind::Undef, type);
  }
  cursor.advanceTo(next);
  return lowerConstant(node, type, depth);
}

semir::ValueId Sema::Impl::parseValue(semir::TypeId type, Cursor &cursor,
                                      unsigned depth) {
  if (Module.Types.get(type).Kind == semir::TypeKind::Metadata) {
    semir::MetadataId metadata = parseMetadataOperand(cursor, depth);
    semir::Value value;
    value.Kind = semir::ValueKind::Metadata;
    value.Type = type;
    value.Data = metadata.getRawEncoding();
    return Module.Values.add(value.Kind, value.Type, value.Data);
  }
  TokenIndex next;
  NodeId node = parseValueNode(this->syntax().Tree, this->syntax().Tokens,
                               cursor.getIndex(), cursor.getEnd(), next);
  if (!node.isValid()) {
    error(DiagnosticID::err_unexpected_eof, cursor.getIndex());
    return makeConstantValue(
        type, Module.Constants.addSimple(semir::ConstantKind::Undef, type));
  }
  TokenIndex start = this->syntax().Tree.getTokenIndex(node);
  TokenKind kind = this->syntax().Tokens.getToken(start).Kind;
  bool leaf = this->syntax().Tree.getNode(node).Flags ==
              static_cast<uint16_t>(ConstantNodeKind::Leaf);
  if (leaf && kind == TokenKind::GlobalName &&
      start.getRawEncoding() + 1 < this->syntax().Tokens.size() &&
      this->syntax()
              .Tokens.getToken(TokenIndex(start.getRawEncoding() + 1))
              .Kind == TokenKind::Less &&
      hasTemplate(stripSigil(this->syntax().Tokens.getSpelling(start)))) {
    Cursor referenceCursor(this->syntax().Tokens, start, cursor.getEnd());
    semir::ConstantId constant =
        parseTemplateReference(type, referenceCursor, depth);
    cursor.advanceTo(referenceCursor.getIndex());
    return makeConstantValue(Module.Constants.get(constant).Type, constant);
  }
  semir::ValueId result;
  if (leaf && kind == TokenKind::LocalName) {
    result = lookupValue(stripSigil(this->syntax().Tokens.getSpelling(start)),
                         start, type);
  } else if (leaf && kind == TokenKind::GlobalName) {
    result = lookupGlobal(stripSigil(this->syntax().Tokens.getSpelling(start)),
                          start, type);
  } else if (leaf && kind == TokenKind::MetaName) {
    std::string name = stripSigil(this->syntax().Tokens.getSpelling(start));
    if (auto value = getConstValue(name))
      result = makeConstantValue(type, *value);
    else {
      error(DiagnosticID::err_unknown_symbol, start, {name});
      result = makeConstantValue(
          type, Module.Constants.addSimple(semir::ConstantKind::Undef, type));
    }
  } else {
    semir::ConstantId constant = lowerConstant(node, type, depth);
    result = makeConstantValue(Module.Constants.get(constant).Type, constant);
  }
  cursor.advanceTo(next);
  return result;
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
    if (this->syntax().Tree.getNodeKind(item) != NodeKind::ModuleItem)
      continue;
    Cursor cursor(this->syntax().Tokens,
                  this->syntax().Tree.getTokenIndex(item),
                  this->syntax().Tree.getEndTokenIndex(item));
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

std::string Sema::Impl::sourceText(const TokenizedBuffer &tokens,
                                   TokenIndex begin, TokenIndex end) {
  std::string text;
  uint32_t previousLine = 0;
  for (uint32_t i = begin.getRawEncoding(); i <= end.getRawEncoding(); ++i) {
    TokenIndex index(i);
    uint32_t line = tokens.getLine(index);
    if (!text.empty())
      text += line != previousLine ? '\n' : ' ';
    text += tokens.getSpelling(index).str();
    previousLine = line;
  }
  return text;
}

std::string Sema::Impl::templateSourceText(const TemplateDef &definition) {
  const ParsedFile &file = definition.File ? *definition.File : Parsed;
  const TokenizedBuffer &tokens = file.Tokens;
  TokenIndex begin = file.Tree.getTokenIndex(definition.Node);
  uint32_t position = begin.getRawEncoding();
  while (position >= 2) {
    uint32_t close = position - 1;
    if (tokens.getToken(TokenIndex(close)).Kind != TokenKind::RBracket)
      break;
    unsigned depth = 0;
    uint32_t open = close;
    for (; open > 0; --open) {
      TokenKind kind = tokens.getToken(TokenIndex(open)).Kind;
      if (kind == TokenKind::RBracket)
        ++depth;
      else if (kind == TokenKind::LBracket) {
        if (--depth == 0)
          break;
      }
    }
    if (open == 0 ||
        tokens.getToken(TokenIndex(open - 1)).Kind != TokenKind::Hash)
      break;
    begin = TokenIndex(open - 1);
    position = open - 1;
  }
  TokenIndex end = file.Tree.getEndTokenIndex(definition.Node);
  std::string text;
  for (NodeId item : file.Items) {
    NodeKind kind = file.Tree.getNodeKind(item);
    if (kind != NodeKind::MetadataDefinition && kind != NodeKind::NamedMetadata)
      continue;
    text += sourceText(tokens, file.Tree.getTokenIndex(item),
                       file.Tree.getEndTokenIndex(item));
    text += "\n";
  }
  uint32_t previousLine = 0;
  for (uint32_t i = begin.getRawEncoding(); i <= end.getRawEncoding(); ++i) {
    TokenIndex index(i);
    const Token &token = tokens.getToken(index);
    uint32_t line = tokens.getLine(index);
    if (!text.empty())
      text += line != previousLine ? '\n' : ' ';
    if (token.Kind == TokenKind::AttrGroup) {
      unsigned group = 0;
      llvm::StringRef number = tokens.getSpelling(index).drop_front();
      number.getAsInteger(10, group);
      auto found = AttributeGroups.find(group);
      bool first = true;
      if (found != AttributeGroups.end()) {
        for (semir::AttributeId id : found->second) {
          const semir::Attribute &attribute = Module.Attributes.get(id);
          if (!first)
            text += ' ';
          first = false;
          llvm::StringRef name = Module.Names.get(attribute.Name);
          if (attribute.Kind == semir::AttributeKind::String) {
            text += name.empty()
                        ? ("\"" + Module.Names.get(attribute.Text).str() + "\"")
                        : name.str();
          } else {
            text += name.str();
            if (attribute.Value)
              text += "(" + std::to_string(attribute.Value) + ")";
          }
        }
      }
      if (first)
        text += tokens.getSpelling(index).str();
    } else {
      text += tokens.getSpelling(index).str();
    }
    previousLine = line;
  }
  return text;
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
  ActiveFunctionInfo = &info;
  InstructionParserContext context{Module,
                                   Module.Functions[info.ID.getRawEncoding()],
                                   this->syntax().Tokens,
                                   this->syntax().Tree,
                                   SourceManagerRef,
                                   *this,
                                   NamedValues,
                                   MetadataDefs,
                                   FileFastMathSeen,
                                   FileFastMathFlags};
  InstructionParser parser(context);
  parser.parse(node, block);
  ActiveFunctionInfo = nullptr;
}

// The predicate names are used by lowering; keep them in one place.
std::optional<unsigned> getPredicate(llvm::StringRef name, bool isFloat) {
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
  return std::nullopt;
}

const Sema::Impl::TemplateDef *
Sema::Impl::findTemplateDefinition(llvm::StringRef name) {
  auto found = Templates.find(name);
  if (found != Templates.end())
    return &found->second;
  std::string key = dependencyTemplateKey(name);
  auto dependency = Templates.find(key);
  if (dependency != Templates.end())
    return &dependency->second;
  if (!importTemplateDependencyTemplate(name))
    return nullptr;
  dependency = Templates.find(key);
  return dependency == Templates.end() ? nullptr : &dependency->second;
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
    if (entry.getValue().Tokens == &P->syntax().Tokens)
      exports->MetaFunctions.try_emplace(entry.getKey(),
                                         std::move(entry.getValue()));
  for (auto &entry : P->ProcMacros)
    if (entry.getValue().Tokens == &P->syntax().Tokens)
      exports->ProcMacros.try_emplace(entry.getKey(),
                                      std::move(entry.getValue()));
  return exports;
}

} // namespace pllvm
