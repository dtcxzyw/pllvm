// SPDX-License-Identifier: Apache-2.0
#include "pllvm/CodeGen/CodeGen.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Linker/Linker.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/TargetSelect.h"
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

namespace pllvm::codegen {

namespace {

llvm::Error makeError(const llvm::Twine &message) {
  return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                 message.str().c_str());
}

llvm::StringRef getOutputKindName(OutputKind kind) {
  switch (kind) {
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

llvm::Expected<std::unique_ptr<llvm::raw_fd_ostream>>
openOutput(llvm::StringRef output) {
  std::error_code error;
  auto stream = std::make_unique<llvm::raw_fd_ostream>(output, error,
                                                       llvm::sys::fs::OF_None);
  if (error)
    return llvm::createStringError(error, "cannot write '%s'",
                                   output.str().c_str());
  return stream;
}

TargetSettings withSplitDwarfFile(const TargetSettings &settings,
                                  llvm::StringRef dwoPath) {
  TargetSettings result = settings;
  if (result.SplitDwarfFile.empty())
    result.SplitDwarfFile = llvm::sys::path::filename(dwoPath).str();
  return result;
}

llvm::Error runSubprocess(llvm::StringRef clangPath,
                          llvm::ArrayRef<std::string> arguments, bool verbose) {
  llvm::SmallVector<llvm::StringRef, 16> argv;
  argv.reserve(arguments.size());
  for (const std::string &argument : arguments)
    argv.push_back(argument);
  if (verbose) {
    llvm::errs() << "pllvm: linking:";
    for (llvm::StringRef argument : argv)
      llvm::errs() << ' ' << argument;
    llvm::errs() << '\n';
  }
  std::string error;
  int result = llvm::sys::ExecuteAndWait(clangPath, argv, std::nullopt, {}, 0,
                                         0, &error);
  if (result != 0) {
    if (!error.empty())
      llvm::errs() << "pllvm: " << error << '\n';
    return makeError("clang failed while linking");
  }
  return llvm::Error::success();
}

/// Runs the clang driver in-process. Returns false without an error when the
/// driver cannot build a compilation and the caller may fall back to a
/// subprocess.
llvm::Expected<bool> runInProcess(llvm::StringRef clangPath,
                                  llvm::ArrayRef<std::string> arguments,
                                  bool verbose) {
  clang::DiagnosticOptions diagnosticOptions;
  clang::TextDiagnosticPrinter printer(llvm::errs(), diagnosticOptions);
  llvm::IntrusiveRefCntPtr<clang::DiagnosticIDs> diagnosticIDs(
      new clang::DiagnosticIDs());
  clang::DiagnosticsEngine diagnostics(diagnosticIDs, diagnosticOptions,
                                       &printer, false);

  clang::driver::Driver driver(clangPath, llvm::sys::getDefaultTargetTriple(),
                               diagnostics);
  driver.setCheckInputsExist(false);

  llvm::SmallVector<const char *, 16> argv;
  argv.reserve(arguments.size());
  for (const std::string &argument : arguments)
    argv.push_back(argument.c_str());

  if (verbose) {
    llvm::errs() << "pllvm: linking: (in-process)";
    for (const char *argument : argv)
      llvm::errs() << ' ' << argument;
    llvm::errs() << '\n';
  }

  std::unique_ptr<clang::driver::Compilation> compilation(
      driver.BuildCompilation(argv));
  if (!compilation)
    return false;

  llvm::SmallVector<std::pair<int, const clang::driver::Command *>, 4>
      failingCommands;
  int result = driver.ExecuteCompilation(*compilation, failingCommands);
  if (result != 0 || diagnostics.hasErrorOccurred())
    return makeError("clang failed while linking");
  return true;
}

} // namespace

void initializeTargets() {
  static bool initialized = false;
  if (initialized)
    return;
  llvm::InitializeAllTargetInfos();
  llvm::InitializeAllTargets();
  llvm::InitializeAllTargetMCs();
  llvm::InitializeAllAsmPrinters();
  llvm::InitializeAllAsmParsers();
  initialized = true;
}

llvm::CodeGenOptLevel parseOptimizationLevel(llvm::StringRef level) {
  if (level.empty() || level == "0")
    return llvm::CodeGenOptLevel::None;
  if (level == "1")
    return llvm::CodeGenOptLevel::Less;
  if (level == "2")
    return llvm::CodeGenOptLevel::Default;
  if (level == "3" || level == "s" || level == "z")
    return llvm::CodeGenOptLevel::Aggressive;
  return llvm::CodeGenOptLevel::Default;
}

llvm::Expected<std::unique_ptr<llvm::TargetMachine>>
createTargetMachine(const TargetSettings &settings,
                    llvm::CodeGenOptLevel level) {
  initializeTargets();

  std::string tripleStorage = settings.Triple;
  if (tripleStorage.empty())
    tripleStorage = llvm::sys::getDefaultTargetTriple();
  llvm::StringRef tripleName = tripleStorage;
  llvm::Triple triple(tripleName);

  std::string error;
  const llvm::Target *target =
      llvm::TargetRegistry::lookupTarget(triple, error);
  if (!target)
    return makeError("cannot select target '" + llvm::Twine(tripleName) +
                     "': " + error);

  llvm::TargetOptions targetOptions;
  if (!settings.DebugCompression.empty() &&
      settings.DebugCompression != "none") {
    if (settings.DebugCompression == "zlib")
      targetOptions.MCOptions.CompressDebugSections =
          llvm::DebugCompressionType::Zlib;
    else if (settings.DebugCompression == "zstd")
      targetOptions.MCOptions.CompressDebugSections =
          llvm::DebugCompressionType::Zstd;
    else
      return makeError("unknown debug compression '" +
                       llvm::Twine(settings.DebugCompression) + "'");
  }
  if (!settings.SplitDwarfFile.empty())
    targetOptions.MCOptions.SplitDwarfFile = settings.SplitDwarfFile;

  std::string cpu = settings.CPU;
  if (cpu.empty() && triple.getArch() == llvm::Triple::x86)
    cpu = "generic";
  std::string tuneCPU = settings.TuneCPU;
  if (tuneCPU.empty())
    tuneCPU = cpu;

  std::string features = settings.Features;
  if (features.empty() && triple.getArch() == llvm::Triple::riscv64 &&
      triple.isOSLinux())
    features = "+m,+a,+f,+d";

  auto machine = std::unique_ptr<llvm::TargetMachine>(
      target->createTargetMachine(triple, cpu, features, targetOptions,
                                  std::nullopt, std::nullopt, level));
  if (!machine)
    return makeError("cannot create target machine for '" +
                     llvm::Twine(tripleName) + "'");
  return std::move(machine);
}

void applyTargetAttributes(llvm::Module &module,
                           const TargetSettings &settings) {
  for (llvm::Function &function : module) {
    if (!settings.CPU.empty() && !function.hasFnAttribute("target-cpu"))
      function.addFnAttr("target-cpu", settings.CPU);
    if (!settings.Features.empty() &&
        !function.hasFnAttribute("target-features"))
      function.addFnAttr("target-features", settings.Features);
    if (!settings.TuneCPU.empty() && !function.hasFnAttribute("tune-cpu"))
      function.addFnAttr("tune-cpu", settings.TuneCPU);
  }
}

llvm::Error verifyModule(llvm::Module &module) {
  std::string message;
  llvm::raw_string_ostream stream(message);
  if (!llvm::verifyModule(module, &stream))
    return llvm::Error::success();
  stream.flush();
  return makeError("invalid module: " + message);
}

llvm::Error writeModuleWithClang(llvm::Module &module, llvm::StringRef output,
                                 const EmissionSettings &settings) {
  auto clangOrErr = llvm::sys::findProgramByName("clang");
  if (!clangOrErr)
    return makeError("cannot find clang for code generation: " +
                     clangOrErr.getError().message());
  if (settings.StripDebugInfo)
    llvm::StripDebugInfo(module);

  llvm::SmallString<128> bitcodePath;
  if (std::error_code error =
          llvm::sys::fs::createTemporaryFile("pllvm", "bc", bitcodePath))
    return llvm::createStringError(error, "cannot create temporary bitcode");
  {
    std::error_code error;
    llvm::raw_fd_ostream stream(bitcodePath, error, llvm::sys::fs::OF_None);
    if (error)
      return llvm::createStringError(error, "cannot write '%s'",
                                     bitcodePath.str().str().c_str());
    llvm::WriteBitcodeToFile(module, stream);
  }

  std::string triple = settings.Target.Triple;
  if (triple.empty())
    triple = llvm::sys::getDefaultTargetTriple();
  llvm::SmallVector<std::string, 16> arguments;
  arguments.push_back(*clangOrErr);
  arguments.push_back("-x");
  arguments.push_back("ir");
  arguments.push_back(bitcodePath.str().str());
  arguments.push_back(settings.Kind == OutputKind::Assembly ? "-S" : "-c");
  arguments.push_back("-o");
  arguments.push_back(output.str());
  arguments.push_back("-target");
  arguments.push_back(triple);
  switch (settings.OptLevel) {
  case llvm::CodeGenOptLevel::None:
    arguments.push_back("-O0");
    break;
  case llvm::CodeGenOptLevel::Less:
    arguments.push_back("-O1");
    break;
  case llvm::CodeGenOptLevel::Default:
    arguments.push_back("-O2");
    break;
  case llvm::CodeGenOptLevel::Aggressive:
    arguments.push_back("-O3");
    break;
  }
  if (!settings.Target.CPU.empty()) {
    arguments.push_back("-Xclang");
    arguments.push_back("-target-cpu");
    arguments.push_back("-Xclang");
    arguments.push_back(settings.Target.CPU);
  }
  if (!settings.Target.Features.empty()) {
    llvm::SmallVector<llvm::StringRef, 8> features;
    llvm::StringRef(settings.Target.Features).split(features, ',');
    for (llvm::StringRef feature : features) {
      feature = feature.trim();
      if (feature.empty())
        continue;
      arguments.push_back("-Xclang");
      arguments.push_back("-target-feature");
      arguments.push_back("-Xclang");
      arguments.push_back(feature.str());
    }
  }
  if (!settings.Target.TuneCPU.empty()) {
    arguments.push_back("-Xclang");
    arguments.push_back("-tune-cpu");
    arguments.push_back("-Xclang");
    arguments.push_back(settings.Target.TuneCPU);
  }
  if (settings.SplitDwarf && settings.Kind == OutputKind::Object) {
    arguments.push_back("-gsplit-dwarf");
    if (!settings.SplitDwarfOutput.empty()) {
      arguments.push_back("-split-dwarf-file");
      arguments.push_back(settings.SplitDwarfOutput);
    }
  }
  if (!settings.Target.DebugCompression.empty() &&
      settings.Target.DebugCompression != "none")
    arguments.push_back("-gz=" + settings.Target.DebugCompression);
  if (settings.DebugInfo || settings.DebugLineTablesOnly)
    arguments.push_back("-g");
  if (settings.DebugCodeView)
    arguments.push_back("-gcodeview");
  if (!settings.DwarfVersion.empty())
    arguments.push_back("-gdwarf-" + settings.DwarfVersion);
  if (!settings.Sanitizers.empty()) {
    std::string sanitizers;
    for (const std::string &sanitizer : settings.Sanitizers) {
      if (!sanitizers.empty())
        sanitizers += ",";
      sanitizers += sanitizer;
    }
    arguments.push_back("-fsanitize=" + sanitizers);
  }
  if (settings.PgoGenerate) {
    arguments.push_back(settings.PgoContextSensitive ? "-fcs-profile-generate"
                                                     : "-fprofile-generate");
  }
  if (!settings.PgoUse.empty())
    arguments.push_back("-fprofile-use=" + settings.PgoUse);
  if (!settings.PgoSample.empty())
    arguments.push_back("-fprofile-sample-use=" + settings.PgoSample);

  auto result = runInProcess(*clangOrErr, arguments, false);
  if (!result) {
    llvm::sys::fs::remove(bitcodePath);
    return result.takeError();
  }
  llvm::Error error = llvm::Error::success();
  if (!*result)
    error = runSubprocess(*clangOrErr, arguments, false);
  llvm::sys::fs::remove(bitcodePath);
  return error;
}

llvm::Error writeModule(llvm::Module &module, llvm::StringRef output,
                        const EmissionSettings &settings) {
  if (llvm::Error error = verifyModule(module))
    return error;

  if (settings.UseClangDriver && (settings.Kind == OutputKind::Object ||
                                  settings.Kind == OutputKind::Assembly))
    return writeModuleWithClang(module, output, settings);

  auto streamOrErr = openOutput(output);
  if (!streamOrErr)
    return streamOrErr.takeError();
  llvm::raw_fd_ostream &stream = **streamOrErr;

  switch (settings.Kind) {
  case OutputKind::LLVMText:
    module.print(stream, nullptr);
    return llvm::Error::success();
  case OutputKind::Bitcode:
    llvm::WriteBitcodeToFile(module, stream);
    return llvm::Error::success();
  case OutputKind::Object:
  case OutputKind::Assembly:
    break;
  }

  std::string triple = settings.Target.Triple;
  if (triple.empty())
    triple = llvm::sys::getDefaultTargetTriple();

  llvm::SmallString<256> dwoPath;
  if (settings.SplitDwarf) {
    dwoPath =
        settings.SplitDwarfOutput.empty() ? output : settings.SplitDwarfOutput;
    llvm::sys::path::replace_extension(dwoPath, "dwo");
  }
  auto machineOrErr = createTargetMachine(
      settings.SplitDwarf ? withSplitDwarfFile(settings.Target, dwoPath)
                          : settings.Target,
      settings.OptLevel);
  if (!machineOrErr)
    return machineOrErr.takeError();
  llvm::TargetMachine &machine = **machineOrErr;

  module.setTargetTriple(llvm::Triple(triple));
  module.setDataLayout(machine.createDataLayout());

  if (settings.StripDebugInfo)
    llvm::StripDebugInfo(module);

  llvm::CodeGenFileType fileType = settings.Kind == OutputKind::Assembly
                                       ? llvm::CodeGenFileType::AssemblyFile
                                       : llvm::CodeGenFileType::ObjectFile;

  std::unique_ptr<llvm::raw_fd_ostream> dwoStream;
  if (settings.SplitDwarf && fileType == llvm::CodeGenFileType::ObjectFile) {
    std::error_code dwoError;
    dwoStream = std::make_unique<llvm::raw_fd_ostream>(dwoPath, dwoError,
                                                       llvm::sys::fs::OF_None);
    if (dwoError)
      return llvm::createStringError(dwoError, "cannot write '%s'",
                                     dwoPath.str().str().c_str());
  }

  llvm::legacy::PassManager passManager;
  if (machine.addPassesToEmitFile(passManager, stream, dwoStream.get(),
                                  fileType))
    return makeError("target cannot emit a " +
                     llvm::Twine(getOutputKindName(settings.Kind)) + " for '" +
                     llvm::Twine(triple) + "'");
  passManager.run(module);
  return llvm::Error::success();
}

llvm::Error linkModule(std::unique_ptr<llvm::Module> source,
                       llvm::Module &destination) {
  if (llvm::Linker::linkModules(destination, std::move(source),
                                llvm::Linker::Flags::OverrideFromSrc))
    return makeError("cannot link module '" +
                     llvm::Twine(destination.getModuleIdentifier()) + "'");
  return llvm::Error::success();
}

llvm::Error
emitCodeGenUnits(llvm::Module &module, unsigned units,
                 llvm::function_ref<llvm::Error(llvm::Module &)> emit) {
  if (units <= 1)
    return emit(module);

  llvm::Error firstError = llvm::Error::success();
  llvm::SplitModule(
      module, units,
      [&](std::unique_ptr<llvm::Module> partition) {
        if (!partition || firstError)
          return;
        if (llvm::Error error = emit(*partition))
          firstError = std::move(error);
      },
      false, true);
  return firstError;
}

llvm::Error linkExecutable(llvm::ArrayRef<std::string> objects,
                           llvm::StringRef output,
                           const LinkSettings &settings) {
  auto clangOrErr = llvm::sys::findProgramByName("clang");
  if (!clangOrErr)
    return makeError("cannot find clang for linking: " +
                     clangOrErr.getError().message());
  llvm::SmallString<256> resolvedClang;
  if (!llvm::sys::fs::real_path(*clangOrErr, resolvedClang))
    *clangOrErr = resolvedClang.str().str();

  llvm::SmallVector<std::string, 16> arguments;
  arguments.push_back(*clangOrErr);
  if (settings.Freestanding)
    arguments.push_back("-nostdlib");
  for (const std::string &object : objects)
    arguments.push_back(object);
  for (const std::string &object : settings.ExtraObjects)
    arguments.push_back(object);
  arguments.push_back("-o");
  arguments.push_back(output.str());
  for (const std::string &path : settings.SearchPaths)
    arguments.push_back("-L" + path);
  for (const std::string &library : settings.Libraries)
    arguments.push_back("-l" + library);
  if (settings.PgoGenerate) {
    arguments.push_back(settings.PgoContextSensitive ? "-fcs-profile-generate"
                                                     : "-fprofile-generate");
    arguments.push_back("-no-pie");
  }
  if (!settings.Triple.empty()) {
    arguments.push_back("-target");
    arguments.push_back(settings.Triple);
  }
  if (!settings.Sanitizers.empty()) {
    std::string sanitizers;
    for (const std::string &sanitizer : settings.Sanitizers) {
      if (!sanitizers.empty())
        sanitizers += ",";
      sanitizers += sanitizer;
    }
    arguments.push_back("-fsanitize=" + sanitizers);
  }
  if (settings.LTO == "thin")
    arguments.push_back("-flto=thin");
  else if (!settings.LTO.empty())
    arguments.push_back("-flto");
  if (settings.Strip == "all")
    arguments.push_back("-s");
  else if (!settings.Strip.empty())
    arguments.push_back("-Wl,--strip-debug");

  if (settings.Driver != LinkDriver::Subprocess) {
    auto result = runInProcess(*clangOrErr, arguments, settings.Verbose);
    if (!result)
      return result.takeError();
    if (*result)
      return llvm::Error::success();
    if (settings.Driver == LinkDriver::InProcess)
      return makeError("clang driver could not build a link command");
  }
  return runSubprocess(*clangOrErr, arguments, settings.Verbose);
}

} // namespace pllvm::codegen
