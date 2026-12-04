// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

bool isMetadataNodeKind(semir::MetadataKind Kind) {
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

void addRequiredFeature(llvm::SmallVectorImpl<llvm::StringRef> &Features,
                        llvm::StringRef Feature) {
  for (llvm::StringRef Existing : Features)
    if (Existing == Feature)
      return;
  Features.push_back(Feature);
}

llvm::SmallVector<llvm::StringRef, 2>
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

std::string unquote(llvm::StringRef Text) {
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
          Result.push_back(static_cast<char>((llvm::hexDigitValue(First) << 4) |
                                             llvm::hexDigitValue(Second)));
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

bool isCIdentifier(llvm::StringRef Name) {
  if (Name.empty())
    return false;
  auto Starts = [](char C) { return llvm::isAlpha(C) || C == '_'; };
  auto Continues = [&](char C) { return Starts(C) || llvm::isDigit(C); };
  if (!Starts(Name.front()))
    return false;
  return llvm::all_of(Name.drop_front(), Continues);
}

bool isCKeyword(llvm::StringRef Name) {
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

bool isReservedCName(llvm::StringRef Name) {
  if (Name.starts_with("_pllvm_"))
    return true;
  if (Name.starts_with("__"))
    return true;
  return Name.size() >= 2 && Name.front() == '_' && llvm::isUpper(Name[1]);
}

bool isValidCName(llvm::StringRef Name) {
  return isCIdentifier(Name) && !isCKeyword(Name) && !isReservedCName(Name);
}

std::string cNameKind(llvm::StringRef Attribute) {
  if (Attribute == "c_struct")
    return "a C struct";
  if (Attribute == "c_union")
    return "a C union";
  if (Attribute == "c_enum")
    return "a C enum";
  return "a C typedef";
}

std::string stripSigil(llvm::StringRef Text) {
  if (!Text.empty() && (Text.front() == '@' || Text.front() == '%' ||
                        Text.front() == '$' || Text.front() == '!'))
    Text = Text.drop_front();
  return unquote(Text);
}

/// Calls stripSigil but avoids materializing the name when it is unquoted,
/// which is the common case for operand names.  Quoted names are unescaped
/// into \p Storage and the returned view points at it.
llvm::StringRef stripSigilRef(llvm::StringRef Text, std::string &Storage) {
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

bool isIntegerTypeName(llvm::StringRef Name) {
  if (Name.size() < 2 || Name[0] != 'i')
    return false;
  return llvm::all_of(Name.drop_front(),
                      [](char C) { return llvm::isDigit(C); });
}

bool isByteTypeName(llvm::StringRef Name) {
  if (Name.size() < 2 || Name[0] != 'b')
    return false;
  return llvm::all_of(Name.drop_front(),
                      [](char C) { return llvm::isDigit(C); });
}

bool isFloatTypeName(llvm::StringRef Name) {
  return Name == "half" || Name == "bfloat" || Name == "float" ||
         Name == "double" || Name == "x86_fp80" || Name == "fp128" ||
         Name == "ppc_fp128";
}

bool isKnownTemplateConstraint(llvm::StringRef Name) {
  return llvm::StringSwitch<bool>(Name)
      .Cases({"any", "integer", "float", "ptr", "numeric", "scalar", "vector",
              "aggregate", "sized"},
             true)
      .Default(false);
}

bool isTypeKeyword(llvm::StringRef Spelling) {
  return Spelling == "void" || Spelling == "ptr" || Spelling == "label" ||
         Spelling == "token" || Spelling == "metadata" || Spelling == "str" ||
         Spelling == "list" || Spelling == "target" || Spelling == "vscale" ||
         isIntegerTypeName(Spelling) || isByteTypeName(Spelling) ||
         isFloatTypeName(Spelling);
}

bool isTypeStart(const Token &Token) {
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

semir::FloatKind getFloatKind(llvm::StringRef Name) {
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

const llvm::fltSemantics &getFloatSemantics(semir::FloatKind Kind) {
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

std::optional<unsigned> getPredicate(llvm::StringRef Name, bool IsFloat);

/// LLVM requires every explicit alignment to be a non-zero power of two.
bool isValidAlignment(uint64_t Value) {
  return Value != 0 && llvm::isPowerOf2_64(Value);
}

/// A getelementptr index is an integer or a vector of integers.
bool isIntegerIndexType(const semir::Module &Module, semir::TypeId Type) {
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
bool isUnresolvedNamedType(const semir::Module &Module, semir::TypeId Type) {
  if (!Type.isValid())
    return false;
  const semir::Type &Record = Module.Types.get(Type);
  return Record.Kind == semir::TypeKind::Struct && (Record.Flags & 2) != 0;
}

/// Parses an LLVM integer literal into an APInt with exactly \p Width bits.
llvm::APInt parseMetadataInteger(llvm::StringRef Text, unsigned Width) {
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
void collectChildNodes(const ParseTree &Tree, NodeId Id,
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

// The predicate names are used by lowering; keep them in one place.
std::optional<unsigned> getPredicate(llvm::StringRef Name, bool IsFloat) {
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

} // namespace pllvm
