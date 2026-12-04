// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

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
          Matching &= llvm::isDigit(Character);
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

} // namespace pllvm
