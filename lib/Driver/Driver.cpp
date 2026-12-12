// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Driver.h"

#include "DriverInternal.h"

#include "pllvm/SemIR/SemIRDump.h"
#include "pllvm/Support/Color.h"
#include "pllvm/Support/Demangle.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "pllvm/Syntax/ParseTreeDump.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Config/llvm-config.h"

#if LLVM_VERSION_MAJOR >= 24
#include "pllvm/Ubi/Ubi.h"
#endif
#include "llvm/IR/LLVMContext.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Linker/Linker.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace pllvm::driver {

static int compileProgram(const Options &Opts, llvm::StringRef Input) {
  if (!Opts.Dialect.empty()) {
    unsigned Dialect = 0;
    if (llvm::StringRef(Opts.Dialect).getAsInteger(10, Dialect) ||
        Dialect != LLVM_VERSION_MAJOR) {
      reportError() << "source requires LLVM dialect " << Opts.Dialect
                    << ", but the compiler targets LLVM " << LLVM_VERSION_MAJOR
                    << '\n';
      return 1;
    }
  }
  SourceManager SourceManager;
  for (llvm::StringRef Path : Opts.SearchPaths)
    SourceManager.addSearchPath(Path);
  for (llvm::StringRef Path : Opts.SystemSearchPaths)
    SourceManager.addSearchPath(Path);
  for (llvm::StringRef Remap : Opts.PathRemaps) {
    size_t Equals = Remap.find('=');
    if (Equals != llvm::StringRef::npos)
      SourceManager.addPathRemap(Remap.take_front(Equals),
                                 Remap.drop_front(Equals + 1));
  }

  if (Input.ends_with(".plli")) {
    auto BufferOrErr = llvm::MemoryBuffer::getFile(Input);
    if (!BufferOrErr) {
      reportError() << "cannot read interface '" << Input << "'\n";
      return 1;
    }
    llvm::outs() << (*BufferOrErr)->getBuffer();
    return 0;
  }

  DiagnosticEngine Diagnostics(SourceManager);
  Diagnostics.setExtraWarnings(Opts.WarnExtra);
  Diagnostics.setFormat(Opts.ErrorFormat == "json" ? DiagnosticFormat::Json
                                                   : DiagnosticFormat::Human);
  TargetConfiguration Target(Opts);
  auto DataLayoutOrErr = Target.dataLayout();
  if (!DataLayoutOrErr) {
    reportError() << llvm::toString(DataLayoutOrErr.takeError()) << '\n';
    return 1;
  }
  std::string DataLayout = std::move(*DataLayoutOrErr);
  std::string InterfaceDataLayout = DataLayout;
  std::string Output = defaultOutputPath(Input, Opts);
  bool Link = !Opts.Check && !Opts.EmitLLVM && !Opts.EmitLLVMText &&
              !Opts.EmitAsm && !Opts.EmitObj && !Opts.Compile;
  if ((Opts.EmitLLVM || Opts.EmitLLVMText) && wantsOptimizationRemarks(Opts)) {
    auto FormatOrErr = parseRemarkFormat(Opts);
    if (!FormatOrErr) {
      reportError() << llvm::toString(FormatOrErr.takeError()) << '\n';
      return 1;
    }
    reportWarning() << "optimization remarks and records require object or "
                       "assembly output; ignoring them for IR output\n";
  }
  ModuleCompiler Compiler(Opts, SourceManager, Diagnostics, Target,
                          std::move(DataLayout), Output, Link);
  std::string ModulePath = Opts.ModulePath;
  if (ModulePath.empty()) {
    llvm::StringRef Stem = llvm::sys::path::stem(Input);
    ModulePath = Stem.str();
  }
  std::string InterfaceInput;
  if (Opts.Iface == "dump" && !llvm::sys::fs::exists(Input)) {
    InterfaceInput = resolveInterfaceModule(Input, Opts.Packages);
    if (!InterfaceInput.empty()) {
      ModulePath = Input.str();
      Input = InterfaceInput;
    }
  }
  ModuleUnit *MainUnit = Compiler.compile(Input, ModulePath, false, Opts.Check);
  if (!MainUnit || Diagnostics.hasErrors()) {
    Diagnostics.print(llvm::errs());
    return 1;
  }
  if (Diagnostics.getWarningCount() != 0)
    Diagnostics.print(llvm::errs());
  if (Opts.DumpParseTree) {
    if (MainUnit->Parsed)
      dumpParseTree(MainUnit->Parsed->Tokens, MainUnit->Parsed->Tree,
                    llvm::outs());
    return 0;
  }
  if (Opts.DumpSemIR) {
    semir::dumpSemIR(*MainUnit->Interface, llvm::outs());
    return 0;
  }
  if (!Opts.Iface.empty()) {
    if (Opts.Iface != "dump") {
      reportError() << "unknown iface command '" << Opts.Iface << "'\n";
      return 1;
    }
    const semir::Module &Interface = *MainUnit->Interface;
    llvm::outs() << "module " << ModulePath << "\n";
    for (const semir::ExportedType &Type : Interface.ExportedTypes)
      llvm::outs() << "type " << Interface.Names.get(Type.Name) << "\n";
    for (const semir::ExportedConstant &Constant : Interface.ExportedConstants)
      llvm::outs() << "constant " << Interface.Names.get(Constant.Name) << "\n";
    for (const semir::MetaItem &Item : Interface.MetaItems) {
      llvm::StringRef Kind = "function";
      if (Item.Kind == semir::MetaItemKind::Template)
        Kind = "template";
      else if (Item.Kind == semir::MetaItemKind::ProcMacro)
        Kind = "proc_macro";
      else if (Item.Kind == semir::MetaItemKind::Macro)
        Kind = "macro";
      llvm::outs() << "meta " << Kind << " " << Interface.Names.get(Item.Name)
                   << "\n";
    }
    for (const semir::Function &Function : Interface.Functions) {
      if (Function.IsImported || Function.Link == semir::Linkage::Internal ||
          Function.Link == semir::Linkage::Private)
        continue;
      std::string Name = Interface.Names.get(Function.Name).str();
      if (Opts.Demangle)
        Name = demangle(Name);
      llvm::outs() << (Function.IsDeclaration ? "declare function "
                                              : "function ")
                   << Name << "\n";
    }
    for (const semir::Global &Global : Interface.Globals) {
      if (Global.IsImported || Global.Link == semir::Linkage::Internal ||
          Global.Link == semir::Linkage::Private)
        continue;
      std::string Name = Interface.Names.get(Global.Name).str();
      if (Opts.Demangle)
        Name = demangle(Name);
      llvm::outs() << (Global.IsDeclaration ? "declare global " : "global ")
                   << Name << "\n";
    }
    return 0;
  }
  if (!Compiler.checkDuplicateExternalSymbols()) {
    Diagnostics.print(llvm::errs());
    return 1;
  }

  if (int Result = writeProgramHeader(Opts, *MainUnit, ModulePath, Output))
    return Result;
  if (int Result = writeProgramInterface(Opts, *MainUnit, ModulePath,
                                         InterfaceDataLayout))
    return Result;

  if (Opts.Check)
    return 0;

  if (!Link)
    return writeProgramOutput(Opts, *MainUnit->LLVM, Output);
  return linkProgram(Opts, Compiler.getUnits(), Output);
}

#if LLVM_VERSION_MAJOR >= 24
static int runUbi(const Options &Opts) {
  if (Opts.Inputs.empty()) {
    reportError() << "--ubi requires at least one LLVM IR input\n";
    return 1;
  }

  llvm::LLVMContext LLVMCtx;
  std::unique_ptr<llvm::Module> Module;
  for (llvm::StringRef Input : Opts.Inputs) {
    llvm::SMDiagnostic ParseError;
    std::unique_ptr<llvm::Module> Part =
        llvm::parseIRFile(Input, ParseError, LLVMCtx);
    if (!Part) {
      ParseError.print(Input.str().c_str(), llvm::errs());
      return 1;
    }
    if (!Module) {
      Module = std::move(Part);
      continue;
    }
    llvm::Linker Linker(*Module);
    if (Linker.linkInModule(std::move(Part))) {
      reportError() << "failed to link LLVM IR inputs\n";
      return 1;
    }
  }

  pllvm::ubi::Options UbiOpts;
  UbiOpts.MaxMemory = Opts.UbiMaxMem;
  UbiOpts.MaxSteps = Opts.UbiMaxSteps;
  UbiOpts.Deterministic = Opts.UbiDeterministic;
  UbiOpts.Seed = Opts.UbiSeed;
  UbiOpts.Entry = Opts.UbiEntry;

  llvm::SmallVector<std::string, 8> GuestArgs;
  GuestArgs.push_back(Opts.UbiArgv0.empty() ? Opts.Inputs.front()
                                            : Opts.UbiArgv0);
  GuestArgs.append(Opts.RunArgs.begin(), Opts.RunArgs.end());

  std::unique_ptr<pllvm::ubi::HostEnvironment> Env;
  if (Opts.UbiDeterministic)
    Env = std::make_unique<pllvm::ubi::DeterministicHostEnvironment>();
  else
    Env = std::make_unique<pllvm::ubi::NativeHostEnvironment>();

  auto Result = pllvm::ubi::runModule(*Module, GuestArgs, UbiOpts, *Env,
                                      llvm::outs(), llvm::errs());
  if (!Result) {
    reportError() << llvm::toString(Result.takeError()) << '\n';
    return 1;
  }
  return Result->ExitCode;
}
#endif

static int runPgoCommand(const Options &Opts) {
  auto Profdata = llvm::sys::findProgramByName("llvm-profdata");
  if (!Profdata) {
    reportError() << "llvm-profdata not found\n";
    return 1;
  }
  llvm::StringRef Command;
  if (Opts.Pgo == "merge")
    Command = "merge";
  else if (Opts.Pgo == "show")
    Command = "show";
  else
    llvm_unreachable("pgo command validated by the option parser");
  llvm::SmallVector<llvm::StringRef, 8> Arguments;
  Arguments.push_back("llvm-profdata");
  Arguments.push_back(Command);
  if (!Opts.Output.empty() && Opts.Pgo == "merge") {
    Arguments.push_back("-o");
    Arguments.push_back(Opts.Output);
  }
  for (const std::string &Input : Opts.Inputs)
    Arguments.push_back(Input);
  std::string Error;
  int Result = llvm::sys::ExecuteAndWait(*Profdata, Arguments, std::nullopt, {},
                                         0, 0, &Error);
  if (Result != 0 && !Error.empty())
    reportError() << Error << '\n';
  return Result;
}

int run(const Options &Opts) {
  setColorMode(Opts.Color);
  if (!Opts.Pgo.empty())
    return runPgoCommand(Opts);
  if (Opts.Ubi) {
#if LLVM_VERSION_MAJOR >= 24
    return runUbi(Opts);
#else
    reportError() << "--ubi requires LLVM 24 or newer\n";
    return 1;
#endif
  }
  if (Opts.Inputs.empty()) {
    // Shared libraries and static archives can be built from linked objects
    // alone, e.g. when the package tool has already compiled the modules.
    if (Opts.Shared || Opts.StaticLib) {
      if (Opts.LinkObjects.empty()) {
        reportError() << "no input files\n";
        return 1;
      }
      return linkProgram(Opts, {}, defaultOutputPath("", Opts));
    }
    reportError() << "no input files\n";
    return 1;
  }
  if (Opts.Inputs.size() != 1) {
    reportError() << "exactly one input file is supported per invocation\n";
    return 1;
  }
  return compileProgram(Opts, Opts.Inputs[0]);
}

} // namespace pllvm::driver
