// SPDX-License-Identifier: Apache-2.0
#include "pllvm/CodeGen/CodeGen.h"

#include "pllvm/Support/Color.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Linker/Linker.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Object/Archive.h"
#include "llvm/Object/ArchiveWriter.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/Utils/SplitModule.h"

#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticIDs.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Driver/Compilation.h"
#include "clang/Driver/Driver.h"
#include "clang/Driver/Job.h"
#include "clang/Frontend/TextDiagnosticPrinter.h"

#include <memory>
#include <string>
#include <utility>

#ifndef PLLVM_CLANG_PATH
#define PLLVM_CLANG_PATH ""
#endif

#if defined(_WIN32)
#include <cstdlib>
#endif

namespace pllvm::codegen {

static llvm::Error makeError(const llvm::Twine &Message) {
  return llvm::createStringError(Message);
}

static std::string formatTripleVersion(llvm::VersionTuple Version) {
  return (llvm::Twine(Version.getMajor()) + "." +
          llvm::Twine(Version.getMinor().value_or(0)) + "." +
          llvm::Twine(Version.getSubminor().value_or(0)))
      .str();
}

std::string canonicalizeTriple(llvm::StringRef Triple) {
  llvm::Triple Parsed(Triple);
  // The generic Darwin OS spelling is accepted by clang, but the driver
  // canonicalizes it to macosx and arm64 before code generation. Emitting the
  // canonical spelling ourselves keeps the module triple and the driver target
  // in sync and avoids -Woverride-module.
  if (Parsed.getOS() != llvm::Triple::Darwin &&
      Parsed.getOS() != llvm::Triple::MacOSX)
    return Parsed.str();
  if (Parsed.getArch() == llvm::Triple::aarch64)
    Parsed.setArchName("arm64");

  llvm::VersionTuple Version = Parsed.getOSVersion();
  if (Version.empty()) {
    // clang fills an unversioned macOS target with the host OS version. That
    // triple component is a Darwin version, which must be translated to the
    // corresponding macOS version before it is written into a macOS triple.
    llvm::Triple Host(llvm::sys::getDefaultTargetTriple());
    if (Host.isOSDarwin())
      Version = Host.getOSVersion();
    if (!Version.empty())
      Parsed.setOSName("darwin" + Version.getAsString());
  }
  llvm::VersionTuple MacOSVersion;
  if (!Version.empty() && Parsed.getMacOSXVersion(MacOSVersion))
    Version = MacOSVersion;

  Parsed.setOS(llvm::Triple::MacOSX);
  std::string OSName = "macosx";
  if (!Version.empty())
    OSName += formatTripleVersion(Version);
  Parsed.setOSName(OSName);
  return Parsed.str();
}

static std::string normalizeDeploymentVersion(llvm::StringRef Version) {
  llvm::SmallVector<llvm::StringRef, 3> Parts;
  Version.split(Parts, '.');
  unsigned Numbers[3] = {0, 0, 0};
  for (size_t I = 0; I != Parts.size() && I != 3; ++I) {
    if (Parts[I].getAsInteger(10, Numbers[I]))
      return Version.str();
  }
  return (llvm::Twine(Numbers[0]) + "." + llvm::Twine(Numbers[1]) + "." +
          llvm::Twine(Numbers[2]))
      .str();
}

std::string withDeploymentTarget(llvm::StringRef Triple,
                                 llvm::StringRef Version) {
  llvm::Triple Parsed(canonicalizeTriple(Triple));
  Parsed.setOS(llvm::Triple::MacOSX);
  std::string OSName = "macosx";
  OSName += normalizeDeploymentVersion(Version);
  Parsed.setOSName(OSName);
  return Parsed.str();
}

/// Locates the clang driver used for code generation and linking. An explicit
/// PLLVM_CLANG overrides the clang installed alongside the linked LLVM, and
/// PATH is the fallback.
static llvm::Expected<std::string> findClang(llvm::StringRef Purpose) {
  if (auto Env = llvm::sys::Process::GetEnv("PLLVM_CLANG");
      Env && !Env->empty()) {
    if (!llvm::sys::fs::can_execute(*Env))
      return makeError(llvm::Twine("cannot execute PLLVM_CLANG='") + *Env +
                       "' for " + Purpose);
    return *Env;
  }
  if (PLLVM_CLANG_PATH[0] != '\0' &&
      llvm::sys::fs::can_execute(PLLVM_CLANG_PATH))
    return std::string(PLLVM_CLANG_PATH);
  auto ClangOrErr = llvm::sys::findProgramByName("clang");
  if (!ClangOrErr)
    return makeError("cannot find clang for " + Purpose + ": " +
                     ClangOrErr.getError().message());
  return *ClangOrErr;
}

static llvm::StringRef getOutputKindName(OutputKind Kind) {
  switch (Kind) {
  case OutputKind::Object:
    return "object file";
  case OutputKind::Assembly:
    return "assembly file";
  case OutputKind::Bitcode:
    return "bitcode file";
  case OutputKind::LLVMText:
    return "LLVM IR file";
  }
  llvm_unreachable("unknown output kind");
}

static llvm::Expected<std::unique_ptr<llvm::raw_fd_ostream>>
openOutput(llvm::StringRef Output) {
  std::error_code Error;
  auto Stream = std::make_unique<llvm::raw_fd_ostream>(Output, Error,
                                                       llvm::sys::fs::OF_None);
  if (Error)
    return llvm::createStringError(Error, llvm::Twine("cannot write '") +
                                              Output + "'");
  return Stream;
}

static TargetSettings withSplitDwarfFile(const TargetSettings &Settings,
                                         llvm::StringRef DwoPath) {
  TargetSettings Result = Settings;
  if (Result.SplitDwarfFile.empty())
    Result.SplitDwarfFile = llvm::sys::path::filename(DwoPath).str();
  return Result;
}

static llvm::StringRef clangAction(llvm::StringRef Purpose) {
  return Purpose == "linking" ? "linking" : "compiling";
}

/// Forwards the selected color mode to clang so diagnostics produced by the
/// clang driver and its jobs follow the same policy as pllvm's own.
static void addColorArguments(llvm::SmallVectorImpl<std::string> &Arguments) {
  switch (getColorMode()) {
  case ColorMode::Auto:
    return;
  case ColorMode::Always:
    Arguments.push_back("-fcolor-diagnostics");
#ifdef _WIN32
    Arguments.push_back("-fansi-escape-codes");
#endif
    return;
  case ColorMode::Never:
    Arguments.push_back("-fno-color-diagnostics");
    return;
  }
  llvm_unreachable("unknown color mode");
}

static llvm::Error runSubprocess(llvm::StringRef ClangPath,
                                 llvm::ArrayRef<std::string> Arguments,
                                 bool Verbose, llvm::StringRef Purpose) {
  llvm::SmallVector<llvm::StringRef, 16> Argv;
  Argv.reserve(Arguments.size());
  for (const std::string &Argument : Arguments)
    Argv.push_back(Argument);
  if (Verbose) {
    reportVerbose() << Purpose << ":";
    for (llvm::StringRef Argument : Argv)
      llvm::errs() << ' ' << Argument;
    llvm::errs() << '\n';
  }
  std::string Error;
  int Result = llvm::sys::ExecuteAndWait(ClangPath, Argv, std::nullopt, {}, 0,
                                         0, &Error);
  if (Result != 0) {
    if (!Error.empty())
      reportError() << Error << '\n';
    return makeError(llvm::Twine("clang failed while ") + clangAction(Purpose));
  }
  return llvm::Error::success();
}

/// Runs the clang driver in-process. Returns false without an error when the
/// driver cannot build a compilation and the caller may fall back to a
/// subprocess.
static llvm::Expected<bool> runInProcess(llvm::StringRef ClangPath,
                                         llvm::ArrayRef<std::string> Arguments,
                                         bool Verbose,
                                         llvm::StringRef Purpose) {
  clang::DiagnosticOptions DiagnosticOptions;
  switch (getColorMode()) {
  case ColorMode::Auto:
    break;
  case ColorMode::Always:
    DiagnosticOptions.setShowColors(clang::ShowColorsKind::On);
    break;
  case ColorMode::Never:
    DiagnosticOptions.setShowColors(clang::ShowColorsKind::Off);
    break;
  }
  clang::TextDiagnosticPrinter Printer(llvm::errs(), DiagnosticOptions);
  llvm::IntrusiveRefCntPtr<clang::DiagnosticIDs> DiagnosticIDs(
      new clang::DiagnosticIDs());
  clang::DiagnosticsEngine Diagnostics(DiagnosticIDs, DiagnosticOptions,
                                       &Printer, false);

  clang::driver::Driver Driver(ClangPath, llvm::sys::getDefaultTargetTriple(),
                               Diagnostics);
  Driver.setCheckInputsExist(false);

  llvm::SmallVector<const char *, 16> Argv;
  Argv.reserve(Arguments.size());
  for (const std::string &Argument : Arguments)
    Argv.push_back(Argument.c_str());

  if (Verbose) {
    reportVerbose() << Purpose << ": (in-process)";
    for (const char *Argument : Argv)
      llvm::errs() << ' ' << Argument;
    llvm::errs() << '\n';
  }

  std::unique_ptr<clang::driver::Compilation> Compilation(
      Driver.BuildCompilation(Argv));
  if (!Compilation)
    return false;

  llvm::SmallVector<std::pair<int, const clang::driver::Command *>, 4>
      FailingCommands;
  int Result = Driver.ExecuteCompilation(*Compilation, FailingCommands);
  // ExecuteCompilation reports failed jobs through FailingCommands; its return
  // value is not a reliable success indicator.
  if (Result != 0 || !FailingCommands.empty() || Diagnostics.hasErrorOccurred())
    return makeError(llvm::Twine("clang failed while ") + clangAction(Purpose));
  return true;
}

void initializeTargets() {
  static bool Initialized = false;
  if (Initialized)
    return;
  llvm::InitializeAllTargetInfos();
  llvm::InitializeAllTargets();
  llvm::InitializeAllTargetMCs();
  llvm::InitializeAllAsmPrinters();
  llvm::InitializeAllAsmParsers();
  Initialized = true;
}

llvm::CodeGenOptLevel parseOptimizationLevel(llvm::StringRef Level) {
  return llvm::StringSwitch<llvm::CodeGenOptLevel>(Level)
      .Cases({"", "0"}, llvm::CodeGenOptLevel::None)
      .Case("1", llvm::CodeGenOptLevel::Less)
      .Case("2", llvm::CodeGenOptLevel::Default)
      .Cases({"3", "s", "z"}, llvm::CodeGenOptLevel::Aggressive)
      .Default(llvm::CodeGenOptLevel::Default);
}

llvm::Expected<std::unique_ptr<llvm::TargetMachine>>
createTargetMachine(const TargetSettings &Settings,
                    llvm::CodeGenOptLevel Level) {
  initializeTargets();

  std::string TripleStorage = Settings.Triple;
  if (TripleStorage.empty())
    TripleStorage = llvm::sys::getDefaultTargetTriple();
  llvm::StringRef TripleName = TripleStorage;
  llvm::Triple Triple(TripleName);

  std::string Error;
  const llvm::Target *Target =
      llvm::TargetRegistry::lookupTarget(Triple, Error);
  if (!Target)
    return makeError("cannot select target '" + llvm::Twine(TripleName) +
                     "': " + Error);

  llvm::TargetOptions TargetOptions;
  if (!Settings.DebugCompression.empty() &&
      Settings.DebugCompression != "none") {
    if (Settings.DebugCompression == "zlib")
      TargetOptions.MCOptions.CompressDebugSections =
          llvm::DebugCompressionType::Zlib;
    else if (Settings.DebugCompression == "zstd")
      TargetOptions.MCOptions.CompressDebugSections =
          llvm::DebugCompressionType::Zstd;
    else
      return makeError("unknown debug compression '" +
                       llvm::Twine(Settings.DebugCompression) + "'");
  }
  if (!Settings.SplitDwarfFile.empty())
    TargetOptions.MCOptions.SplitDwarfFile = Settings.SplitDwarfFile;

  std::string Cpu = Settings.CPU;
  if (Cpu.empty() && Triple.getArch() == llvm::Triple::x86)
    Cpu = "generic";
  std::string TuneCpu = Settings.TuneCPU;
  if (TuneCpu.empty())
    TuneCpu = Cpu;

  std::string Features = Settings.Features;
  if (Features.empty() && Triple.getArch() == llvm::Triple::riscv64 &&
      Triple.isOSLinux())
    Features = "+m,+a,+f,+d";

  auto Machine = std::unique_ptr<llvm::TargetMachine>(
      Target->createTargetMachine(Triple, Cpu, Features, TargetOptions,
                                  std::nullopt, std::nullopt, Level));
  if (!Machine)
    return makeError("cannot create target machine for '" +
                     llvm::Twine(TripleName) + "'");
  return Machine;
}

void applyTargetAttributes(llvm::Module &Module,
                           const TargetSettings &Settings) {
  for (llvm::Function &Function : Module) {
    if (!Settings.CPU.empty() && !Function.hasFnAttribute("target-cpu"))
      Function.addFnAttr("target-cpu", Settings.CPU);
    if (!Settings.Features.empty() &&
        !Function.hasFnAttribute("target-features"))
      Function.addFnAttr("target-features", Settings.Features);
    if (!Settings.TuneCPU.empty() && !Function.hasFnAttribute("tune-cpu"))
      Function.addFnAttr("tune-cpu", Settings.TuneCPU);
  }
}

llvm::Error verifyModule(llvm::Module &Module) {
  std::string Message;
  llvm::raw_string_ostream Stream(Message);
  if (!llvm::verifyModule(Module, &Stream))
    return llvm::Error::success();
  Stream.flush();
  return makeError("invalid module: " + Message);
}

static llvm::Error writeModuleWithClang(llvm::Module &Module,
                                        llvm::StringRef Output,
                                        const EmissionSettings &Settings) {
  auto ClangOrErr = findClang("code generation");
  if (!ClangOrErr)
    return ClangOrErr.takeError();
  if (Settings.StripDebugInfo)
    llvm::StripDebugInfo(Module);

  std::string Triple = Settings.Target.Triple;
  if (Triple.empty())
    Triple = llvm::sys::getDefaultTargetTriple();
  Triple = canonicalizeTriple(Triple);
  llvm::Triple ParsedTriple(Triple);
  if (!Settings.Target.DeploymentTarget.empty()) {
    if (!ParsedTriple.isOSDarwin())
      return makeError(
          "--deployment-target is only supported for macOS targets");
    Triple = withDeploymentTarget(Triple, Settings.Target.DeploymentTarget);
  }
  // clang warns when the module triple differs from the driver target. Keep
  // the module in the same canonical spelling the driver uses.
  Module.setTargetTriple(llvm::Triple(Triple));

  llvm::SmallString<128> BitcodePath;
  if (std::error_code Error =
          llvm::sys::fs::createTemporaryFile("pllvm", "bc", BitcodePath))
    return llvm::createStringError(Error, "cannot create temporary bitcode");
  {
    std::error_code Error;
    llvm::raw_fd_ostream Stream(BitcodePath, Error, llvm::sys::fs::OF_None);
    if (Error)
      return llvm::createStringError(Error, llvm::Twine("cannot write '") +
                                                BitcodePath.str() + "'");
    llvm::WriteBitcodeToFile(Module, Stream);
  }

  llvm::SmallVector<std::string, 16> Arguments;
  Arguments.reserve(32);
  Arguments.push_back(*ClangOrErr);
  addColorArguments(Arguments);
  Arguments.push_back("-x");
  Arguments.push_back("ir");
  Arguments.push_back(BitcodePath.str().str());
  Arguments.push_back(Settings.Kind == OutputKind::Assembly ? "-S" : "-c");
  Arguments.push_back("-o");
  Arguments.push_back(Output.str());
  Arguments.push_back("-target");
  Arguments.push_back(Triple);
  switch (Settings.OptLevel) {
  case llvm::CodeGenOptLevel::None:
    Arguments.push_back("-O0");
    break;
  case llvm::CodeGenOptLevel::Less:
    Arguments.push_back("-O1");
    break;
  case llvm::CodeGenOptLevel::Default:
    Arguments.push_back("-O2");
    break;
  case llvm::CodeGenOptLevel::Aggressive:
    Arguments.push_back("-O3");
    break;
  }
  if (!Settings.Target.CPU.empty()) {
    Arguments.push_back("-Xclang");
    Arguments.push_back("-target-cpu");
    Arguments.push_back("-Xclang");
    Arguments.push_back(Settings.Target.CPU);
  }
  if (!Settings.Target.Features.empty()) {
    llvm::SmallVector<llvm::StringRef, 8> Features;
    llvm::StringRef(Settings.Target.Features).split(Features, ',');
    for (llvm::StringRef Feature : Features) {
      Feature = Feature.trim();
      if (Feature.empty())
        continue;
      Arguments.push_back("-Xclang");
      Arguments.push_back("-target-feature");
      Arguments.push_back("-Xclang");
      Arguments.push_back(Feature.str());
    }
  }
  if (!Settings.Target.TuneCPU.empty()) {
    Arguments.push_back("-Xclang");
    Arguments.push_back("-tune-cpu");
    Arguments.push_back("-Xclang");
    Arguments.push_back(Settings.Target.TuneCPU);
  }
  if (Settings.SplitDwarf && Settings.Kind == OutputKind::Object) {
    Arguments.push_back("-gsplit-dwarf");
    if (!Settings.SplitDwarfOutput.empty()) {
      Arguments.push_back("-split-dwarf-file");
      Arguments.push_back(Settings.SplitDwarfOutput);
    }
  }
  if (!Settings.Target.DebugCompression.empty() &&
      Settings.Target.DebugCompression != "none")
    Arguments.push_back("-gz=" + Settings.Target.DebugCompression);
  if (Settings.DebugInfo || Settings.DebugLineTablesOnly)
    Arguments.push_back("-g");
  if (Settings.DebugCodeView)
    Arguments.push_back("-gcodeview");
  if (!Settings.DwarfVersion.empty())
    Arguments.push_back("-gdwarf-" + Settings.DwarfVersion);
  if (!Settings.Sanitizers.empty()) {
    Arguments.push_back("-fsanitize=" + llvm::join(Settings.Sanitizers, ","));
  }
  if (Settings.PgoGenerate) {
    Arguments.push_back(Settings.PgoContextSensitive ? "-fcs-profile-generate"
                                                     : "-fprofile-generate");
  }
  if (!Settings.PgoUse.empty())
    Arguments.push_back("-fprofile-use=" + Settings.PgoUse);
  if (!Settings.PgoSample.empty())
    Arguments.push_back("-fprofile-sample-use=" + Settings.PgoSample);

  for (const std::string &Remark : Settings.RpassRemarks)
    Arguments.push_back("-Rpass=" + Remark);
  for (const std::string &Remark : Settings.RpassMissedRemarks)
    Arguments.push_back("-Rpass-missed=" + Remark);
  for (const std::string &Remark : Settings.RpassAnalysisRemarks)
    Arguments.push_back("-Rpass-analysis=" + Remark);
  for (const std::string &Remark : Settings.RemarkGroups)
    Arguments.push_back("-R" + Remark);
  if (Settings.SaveOptimizationRecord) {
    if (Settings.OptimizationRecordFormatSet)
      Arguments.push_back("-fsave-optimization-record=" +
                          Settings.OptimizationRecordFormat);
    else
      Arguments.push_back("-fsave-optimization-record");
    if (!Settings.OptimizationRecordFile.empty())
      Arguments.push_back("-foptimization-record-file=" +
                          Settings.OptimizationRecordFile);
    if (!Settings.OptimizationRecordPasses.empty())
      Arguments.push_back("-foptimization-record-passes=" +
                          Settings.OptimizationRecordPasses);
  }
  if (Settings.DiagnosticsShowHotness)
    Arguments.push_back("-fdiagnostics-show-hotness");

  auto Result =
      runInProcess(*ClangOrErr, Arguments, Settings.Verbose, "codegen");
  if (!Result) {
    llvm::sys::fs::remove(BitcodePath);
    return Result.takeError();
  }
  llvm::Error Error = llvm::Error::success();
  if (!*Result)
    Error = runSubprocess(*ClangOrErr, Arguments, Settings.Verbose, "codegen");
  llvm::sys::fs::remove(BitcodePath);
  return Error;
}

llvm::Error writeModule(llvm::Module &Module, llvm::StringRef Output,
                        const EmissionSettings &Settings) {
  if (llvm::Error Error = verifyModule(Module))
    return Error;

  if (Settings.UseClangDriver && (Settings.Kind == OutputKind::Object ||
                                  Settings.Kind == OutputKind::Assembly))
    return writeModuleWithClang(Module, Output, Settings);

  std::string Triple = Settings.Target.Triple;
  if (Triple.empty())
    Triple = llvm::sys::getDefaultTargetTriple();
  Triple = canonicalizeTriple(Triple);
  if (!Settings.Target.DeploymentTarget.empty()) {
    if (!llvm::Triple(Triple).isOSDarwin())
      return makeError(
          "--deployment-target is only supported for macOS targets");
    Triple = withDeploymentTarget(Triple, Settings.Target.DeploymentTarget);
  }
  Module.setTargetTriple(llvm::Triple(Triple));

  auto StreamOrErr = openOutput(Output);
  if (!StreamOrErr)
    return StreamOrErr.takeError();
  llvm::raw_fd_ostream &Stream = **StreamOrErr;

  switch (Settings.Kind) {
  case OutputKind::LLVMText:
    Module.print(Stream, nullptr);
    return llvm::Error::success();
  case OutputKind::Bitcode:
    llvm::WriteBitcodeToFile(Module, Stream);
    return llvm::Error::success();
  case OutputKind::Object:
  case OutputKind::Assembly:
    break;
  }

  llvm::SmallString<256> DwoPath;
  if (Settings.SplitDwarf) {
    DwoPath =
        Settings.SplitDwarfOutput.empty() ? Output : Settings.SplitDwarfOutput;
    llvm::sys::path::replace_extension(DwoPath, "dwo");
  }
  auto MachineOrErr = createTargetMachine(
      Settings.SplitDwarf ? withSplitDwarfFile(Settings.Target, DwoPath)
                          : Settings.Target,
      Settings.OptLevel);
  if (!MachineOrErr)
    return MachineOrErr.takeError();
  llvm::TargetMachine &Machine = **MachineOrErr;

  Module.setDataLayout(Machine.createDataLayout());

  if (Settings.StripDebugInfo)
    llvm::StripDebugInfo(Module);

  llvm::CodeGenFileType FileType = Settings.Kind == OutputKind::Assembly
                                       ? llvm::CodeGenFileType::AssemblyFile
                                       : llvm::CodeGenFileType::ObjectFile;

  std::unique_ptr<llvm::raw_fd_ostream> DwoStream;
  if (Settings.SplitDwarf && FileType == llvm::CodeGenFileType::ObjectFile) {
    std::error_code DwoError;
    DwoStream = std::make_unique<llvm::raw_fd_ostream>(DwoPath, DwoError,
                                                       llvm::sys::fs::OF_None);
    if (DwoError)
      return llvm::createStringError(DwoError, llvm::Twine("cannot write '") +
                                                   DwoPath.str() + "'");
  }

  llvm::legacy::PassManager PassManager;
  if (Machine.addPassesToEmitFile(PassManager, Stream, DwoStream.get(),
                                  FileType))
    return makeError("target cannot emit a " +
                     llvm::Twine(getOutputKindName(Settings.Kind)) + " for '" +
                     llvm::Twine(Triple) + "'");
  PassManager.run(Module);
  return llvm::Error::success();
}

llvm::Error linkModule(std::unique_ptr<llvm::Module> Source,
                       llvm::Module &Destination) {
  if (llvm::Linker::linkModules(Destination, std::move(Source),
                                llvm::Linker::Flags::OverrideFromSrc))
    return makeError("cannot link module '" +
                     llvm::Twine(Destination.getModuleIdentifier()) + "'");
  return llvm::Error::success();
}

llvm::Error
emitCodeGenUnits(llvm::Module &Module, unsigned Units,
                 llvm::function_ref<llvm::Error(llvm::Module &)> Emit) {
  if (Units <= 1)
    return Emit(Module);

  llvm::Error FirstError = llvm::Error::success();
  llvm::SplitModule(
      Module, Units,
      [&](std::unique_ptr<llvm::Module> Partition) {
        if (!Partition || FirstError)
          return;
        if (llvm::Error Error = Emit(*Partition))
          FirstError = std::move(Error);
      },
      false, true);
  return FirstError;
}

static llvm::object::Archive::Kind
archiveKindForTriple(llvm::StringRef Triple) {
  llvm::Triple Parsed(Triple.empty() ? llvm::sys::getDefaultTargetTriple()
                                     : Triple);
  if (Parsed.isOSBinFormatCOFF())
    return llvm::object::Archive::K_COFF;
  if (Parsed.isOSBinFormatMachO())
    return llvm::object::Archive::K_DARWIN;
  return llvm::object::Archive::K_GNU;
}

/// Returns true when LinkArgs already select Option, including options
/// forwarded through -Wl, or /link.
static bool hasLinkerOption(llvm::ArrayRef<std::string> LinkArgs,
                            llvm::StringRef Option) {
  for (llvm::StringRef Arg : LinkArgs) {
    std::string Lower = Arg.lower();
    if (llvm::StringRef(Lower).contains(Option))
      return true;
  }
  return false;
}

#if defined(_WIN32)
namespace {

/// clang trusts LIB (and LIBPATH) from the environment when it links Windows
/// targets. Those variables describe the host toolchain, so an x86 link started
/// from an x64 shell searches x64 import libraries and fails. Hide them while
/// linking for another architecture; the driver then discovers the target
/// toolchain itself.
class ScopedHostLibEnv {
public:
  explicit ScopedHostLibEnv(bool Hide) {
    if (!Hide)
      return;
    if (auto Value = llvm::sys::Process::GetEnv("LIB")) {
      Lib = *Value;
      HaveLib = true;
      _putenv_s("LIB", "");
    }
    if (auto Value = llvm::sys::Process::GetEnv("LIBPATH")) {
      LibPath = *Value;
      HaveLibPath = true;
      _putenv_s("LIBPATH", "");
    }
  }

  ~ScopedHostLibEnv() {
    if (HaveLib)
      _putenv_s("LIB", Lib.c_str());
    if (HaveLibPath)
      _putenv_s("LIBPATH", LibPath.c_str());
  }

  ScopedHostLibEnv(const ScopedHostLibEnv &) = delete;
  ScopedHostLibEnv &operator=(const ScopedHostLibEnv &) = delete;

private:
  std::string Lib;
  std::string LibPath;
  bool HaveLib = false;
  bool HaveLibPath = false;
};

} // namespace
#endif

llvm::Error writeStaticArchive(llvm::ArrayRef<std::string> Objects,
                               llvm::StringRef Output, llvm::StringRef Triple) {
  llvm::SmallVector<llvm::NewArchiveMember, 8> Members;
  llvm::SmallVector<std::string, 8> MemberNames;
  Members.reserve(Objects.size());
  MemberNames.reserve(Objects.size());
  for (const std::string &Object : Objects) {
    auto Member =
        llvm::NewArchiveMember::getFile(Object, /*Deterministic=*/true);
    if (!Member)
      return Member.takeError();
    Members.push_back(std::move(*Member));
    // Archive members are named by file name so the archive does not embed the
    // directory of the object or a random temporary name.
    MemberNames.push_back(llvm::sys::path::filename(Object).str());
  }
  for (size_t I = 0; I != Members.size(); ++I)
    Members[I].MemberName = MemberNames[I];
  return llvm::writeArchive(Output, Members,
                            llvm::SymtabWritingMode::NormalSymtab,
                            archiveKindForTriple(Triple),
                            /*Deterministic=*/true, /*Thin=*/false);
}

/// dsymutil gathers the DWARF from the temporary object files into a .dSYM
/// bundle. It must run before linkProgram removes those objects, because the
/// linked image only records their paths in its debug map.
static llvm::Error createDSYM(llvm::StringRef Output,
                              llvm::StringRef TripleName, bool Verbose) {
  llvm::Triple TargetTriple(TripleName);
  if (!TargetTriple.isOSDarwin())
    return llvm::Error::success();
  // Cross-linking a Darwin target from another host still needs a Darwin
  // dsymutil. Do not make that path depend on a host tool that may be absent.
  if (!llvm::Triple(llvm::sys::getDefaultTargetTriple()).isOSDarwin())
    return llvm::Error::success();

  auto DsymOrErr = llvm::sys::findProgramByName("dsymutil");
  if (!DsymOrErr)
    return makeError("cannot find dsymutil for the debug information: " +
                     DsymOrErr.getError().message());

  llvm::SmallString<256> DSYMPath(Output);
  DSYMPath += ".dSYM";
  if (llvm::sys::fs::exists(DSYMPath)) {
    std::error_code Error;
    if (llvm::sys::fs::is_directory(DSYMPath))
      Error = llvm::sys::fs::remove_directories(DSYMPath);
    else
      Error = llvm::sys::fs::remove(DSYMPath);
    if (Error)
      return llvm::createStringError(Error, llvm::Twine("cannot replace '") +
                                                DSYMPath + "'");
  }

  llvm::SmallVector<llvm::StringRef, 4> Arguments;
  Arguments.push_back(*DsymOrErr);
  Arguments.push_back(Output);
  Arguments.push_back("-o");
  Arguments.push_back(DSYMPath);
  if (Verbose) {
    reportVerbose() << "dsymutil:";
    for (llvm::StringRef Argument : Arguments)
      llvm::errs() << ' ' << Argument;
    llvm::errs() << '\n';
  }
  std::string Error;
  int Result = llvm::sys::ExecuteAndWait(*DsymOrErr, Arguments, std::nullopt,
                                         {}, 0, 0, &Error);
  if (Result != 0) {
    if (!Error.empty())
      reportError() << Error << '\n';
    return makeError("dsymutil failed for '" + llvm::Twine(Output) + "'");
  }
  return llvm::Error::success();
}

llvm::Error linkExecutable(llvm::ArrayRef<std::string> Objects,
                           llvm::StringRef Output,
                           const LinkSettings &Settings) {
  auto ClangOrErr = findClang("linking");
  if (!ClangOrErr)
    return ClangOrErr.takeError();
  llvm::SmallString<256> ResolvedClang;
  if (!llvm::sys::fs::real_path(*ClangOrErr, ResolvedClang))
    *ClangOrErr = ResolvedClang.str().str();

  std::string TargetName = Settings.Triple.empty()
                               ? llvm::sys::getDefaultTargetTriple()
                               : Settings.Triple;
  TargetName = canonicalizeTriple(TargetName);
  llvm::Triple Triple(TargetName);
  if (!Settings.DeploymentTarget.empty()) {
    if (!Triple.isOSDarwin())
      return makeError(
          "--deployment-target is only supported for macOS targets");
    TargetName = withDeploymentTarget(TargetName, Settings.DeploymentTarget);
    Triple = llvm::Triple(TargetName);
  }
  if (!Settings.RPaths.empty() && Triple.isOSWindows())
    return makeError("--rpath is not supported for Windows targets");
#if defined(_WIN32)
  llvm::Triple HostTriple(llvm::sys::getDefaultTargetTriple());
  bool CrossArch = Triple.isOSWindows() && HostTriple.isOSWindows() &&
                   Triple.getArch() != HostTriple.getArch();
  ScopedHostLibEnv HideHostLibEnv(CrossArch);
#endif

  llvm::SmallVector<std::string, 16> Arguments;
  Arguments.reserve(16 + Objects.size() + Settings.ExtraObjects.size() +
                    Settings.SearchPaths.size() + Settings.Libraries.size() +
                    Settings.LinkArgs.size());
  Arguments.push_back(*ClangOrErr);
  addColorArguments(Arguments);
  if (Settings.Freestanding)
    Arguments.push_back("-nostdlib");
  for (const std::string &Object : Objects)
    Arguments.push_back(Object);
  for (const std::string &Object : Settings.ExtraObjects)
    Arguments.push_back(Object);
  Arguments.push_back("-o");
  Arguments.push_back(Output.str());
  if (Settings.Shared) {
    Arguments.push_back("-shared");
    if (Triple.isOSDarwin() &&
        !hasLinkerOption(Settings.LinkArgs, "-install_name")) {
      // A relocatable dylib names itself relative to an rpath. Consumers add
      // the search path with --rpath or [build].rpath.
      Arguments.push_back("-Wl,-install_name,@rpath/" +
                          llvm::sys::path::filename(Output).str());
    }
    if (Triple.isOSWindows()) {
      // lld-link names the import library after /IMPLIB. Derive one unless the
      // caller already chose a path.
      if (!hasLinkerOption(Settings.LinkArgs, "/implib") &&
          !hasLinkerOption(Settings.LinkArgs, "-implib")) {
        Arguments.push_back("-Xlinker");
        Arguments.push_back((llvm::Twine("/IMPLIB:") + Output + ".lib").str());
      }
    }
  }
  for (const std::string &Path : Settings.SearchPaths)
    Arguments.push_back("-L" + Path);
  for (const std::string &Library : Settings.Libraries)
    Arguments.push_back("-l" + Library);
  for (const std::string &Argument : Settings.LinkArgs)
    Arguments.push_back(Argument);
  if (Settings.PgoGenerate) {
    Arguments.push_back(Settings.PgoContextSensitive ? "-fcs-profile-generate"
                                                     : "-fprofile-generate");
    Arguments.push_back("-no-pie");
  }
  Arguments.push_back("-target");
  Arguments.push_back(TargetName);
  for (const std::string &RPath : Settings.RPaths)
    Arguments.push_back("-Wl,-rpath," + RPath);
  if (!Settings.Subsystem.empty()) {
    if (!Triple.isOSWindows())
      return makeError("--subsystem is only supported for Windows targets");
    Arguments.push_back("-Xlinker");
    std::string SubsystemName = llvm::StringRef(Settings.Subsystem).upper();
    Arguments.push_back("/SUBSYSTEM:" + SubsystemName);
  }
  if (!Settings.EntryPoint.empty() &&
      !hasLinkerOption(Settings.LinkArgs, "/entry")) {
    Arguments.push_back("-Xlinker");
    Arguments.push_back("/ENTRY:" + Settings.EntryPoint);
  }
  if (Settings.DebugInfo && Settings.Strip.empty() && Triple.isOSWindows() &&
      !hasLinkerOption(Settings.LinkArgs, "/debug")) {
    Arguments.push_back("-Xlinker");
    Arguments.push_back("/DEBUG");
  }
  if (!Settings.Sanitizers.empty()) {
    Arguments.push_back("-fsanitize=" + llvm::join(Settings.Sanitizers, ","));
  }
  if (Settings.LTO == "thin")
    Arguments.push_back("-flto=thin");
  else if (!Settings.LTO.empty())
    Arguments.push_back("-flto");
  for (const std::string &Remark : Settings.RpassRemarks)
    Arguments.push_back("-Rpass=" + Remark);
  for (const std::string &Remark : Settings.RpassMissedRemarks)
    Arguments.push_back("-Rpass-missed=" + Remark);
  for (const std::string &Remark : Settings.RpassAnalysisRemarks)
    Arguments.push_back("-Rpass-analysis=" + Remark);
  for (const std::string &Remark : Settings.RemarkGroups)
    Arguments.push_back("-R" + Remark);
  if (Settings.SaveOptimizationRecord) {
    if (Settings.OptimizationRecordFormatSet)
      Arguments.push_back("-fsave-optimization-record=" +
                          Settings.OptimizationRecordFormat);
    else
      Arguments.push_back("-fsave-optimization-record");
    if (!Settings.OptimizationRecordFile.empty())
      Arguments.push_back("-foptimization-record-file=" +
                          Settings.OptimizationRecordFile);
    if (!Settings.OptimizationRecordPasses.empty())
      Arguments.push_back("-foptimization-record-passes=" +
                          Settings.OptimizationRecordPasses);
  }
  if (Settings.DiagnosticsShowHotness)
    Arguments.push_back("-fdiagnostics-show-hotness");
  if (Settings.Strip == "all") {
    if (Triple.isOSWindows())
      Arguments.push_back("-Wl,/DEBUG:NONE");
    else
      Arguments.push_back("-s");
  } else if (!Settings.Strip.empty()) {
    if (Triple.isOSWindows())
      Arguments.push_back("-Wl,/DEBUG:NONE");
    else if (Triple.isOSDarwin())
      Arguments.push_back("-Wl,-S");
    else
      Arguments.push_back("-Wl,--strip-debug");
  }

  llvm::Error LinkError = llvm::Error::success();
  if (Settings.Driver != LinkDriver::Subprocess) {
    auto Result =
        runInProcess(*ClangOrErr, Arguments, Settings.Verbose, "linking");
    if (!Result)
      return Result.takeError();
    if (*Result)
      LinkError = llvm::Error::success();
    else if (Settings.Driver == LinkDriver::InProcess)
      return makeError("clang driver could not build a link command");
    else
      LinkError =
          runSubprocess(*ClangOrErr, Arguments, Settings.Verbose, "linking");
  } else {
    LinkError =
        runSubprocess(*ClangOrErr, Arguments, Settings.Verbose, "linking");
  }
  if (LinkError)
    return LinkError;
  // LTO keeps debug information in the linked image; there are no per-object
  // debug maps for dsymutil to consume.
  if (Settings.DebugInfo && Settings.Strip.empty() && Settings.LTO.empty())
    return createDSYM(Output, TargetName, Settings.Verbose);
  return llvm::Error::success();
}

} // namespace pllvm::codegen
