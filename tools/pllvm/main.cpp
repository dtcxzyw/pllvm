// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Driver.h"
#include "pllvm/Driver/Library.h"
#include "pllvm/Driver/Options.h"
#include "pllvm/Support/Color.h"
#include "pllvm/Support/Demangle.h"
#include "pllvm/Support/Version.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/PrettyStackTrace.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdint>
#include <cstdlib>
#include <string>

int main(int argc, char **argv);

static std::string executableDirectory(const char *Argv0) {
  std::string Executable = llvm::sys::fs::getMainExecutable(
      Argv0, reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(&main)));
  llvm::SmallString<256> Directory(Executable);
  llvm::sys::path::remove_filename(Directory);
  return Directory.str().str();
}

static void configureLibrarySource(const char *Argv0) {
  if (auto Directory = llvm::sys::Process::GetEnv("PLLVM_LIBRARY_DIR");
      Directory && !Directory->empty() &&
      llvm::sys::fs::is_directory(*Directory)) {
    pllvm::library::setLibraryDirectory(*Directory);
    return;
  }
  std::string ExecutableDir = executableDirectory(Argv0);
  llvm::SmallString<256> Installed(ExecutableDir);
  llvm::sys::path::append(Installed, "..", "share", "pllvm");
  llvm::sys::path::append(Installed, "library");
  if (llvm::sys::fs::is_directory(Installed)) {
    pllvm::library::setLibraryDirectory(Installed);
    return;
  }
  llvm::SmallString<256> Source(PLLVM_SOURCE_DIR);
  llvm::sys::path::append(Source, "library");
  if (llvm::sys::fs::is_directory(Source))
    pllvm::library::setLibraryDirectory(Source);
}

static std::string installedPythonDirectory(const char *Argv0) {
  if (auto Directory = llvm::sys::Process::GetEnv("PLLVM_PYTHONPATH");
      Directory && !Directory->empty() &&
      llvm::sys::fs::is_directory(*Directory))
    return *Directory;
  std::string ExecutableDir = executableDirectory(Argv0);
  llvm::SmallString<256> Candidate(ExecutableDir);
  llvm::sys::path::append(Candidate, "..", "share", "pllvm", "python");
  return llvm::sys::fs::is_directory(Candidate) ? Candidate.str().str()
                                                : std::string();
}

static std::string findPython() {
  if (auto Python = llvm::sys::Process::GetEnv("PLLVM_PYTHON");
      Python && !Python->empty())
    return *Python;
  for (const char *Name : {"python3", "python"}) {
    auto Program = llvm::sys::findProgramByName(Name);
    if (Program)
      return *Program;
  }
  return {};
}

static bool isPackageCommand(llvm::StringRef Argument) {
  return llvm::StringSwitch<bool>(Argument)
      .Cases({"new", "init", "build", "run", "add", "remove", "tree", "clean",
              "vendor", "fetch", "update", "test", "bench", "check", "fix",
              "metadata", "export", "ubi"},
             true)
      .Default(false);
}

static void setEnvVar(const char *Name, llvm::StringRef Value) {
#ifdef _WIN32
  (void)_putenv_s(Name, Value.str().c_str());
#else
  (void)setenv(Name, Value.str().c_str(), 1);
#endif
}

static int runPackageCommand(int Argc, char **Argv) {
  llvm::SmallString<256> CompilerPath;
  if (llvm::sys::fs::real_path(Argv[0], CompilerPath))
    CompilerPath = Argv[0];
  setEnvVar("PLLVM_COMPILER", CompilerPath);

  llvm::SmallVector<llvm::StringRef, 16> Arguments;
  std::string Program;
  std::string SourceDirectory;
  std::string PythonDirectory = installedPythonDirectory(Argv[0]);
  if (!PythonDirectory.empty()) {
    Program = findPython();
    if (Program.empty()) {
      pllvm::reportError()
          << "Python 3.11 or newer is required for package commands\n";
      return 1;
    }
    setEnvVar("PYTHONPATH", PythonDirectory);
    Arguments.push_back(Program);
    Arguments.push_back("-m");
    Arguments.push_back("pllvm_pkg");
  } else {
    auto Uv = llvm::sys::findProgramByName("uv");
    if (!Uv) {
      pllvm::reportError()
          << "uv is required to run package commands from a source tree\n";
      return 1;
    }
    Program = *Uv;
    SourceDirectory = PLLVM_SOURCE_DIR;
    if (!llvm::sys::fs::is_directory(SourceDirectory)) {
      pllvm::reportError() << "package tooling is not installed; expected "
                              "share/pllvm/python next to the executable\n";
      return 1;
    }
    llvm::SmallString<256> PythonPath(SourceDirectory);
    llvm::sys::path::append(PythonPath, "python");
    setEnvVar("PYTHONPATH", PythonPath);
    Arguments.push_back(Program);
    Arguments.push_back("run");
    Arguments.push_back("--project");
    Arguments.push_back(SourceDirectory);
    Arguments.push_back("python");
    Arguments.push_back("-m");
    Arguments.push_back("pllvm_pkg");
  }
  for (int I = 1; I < Argc; ++I)
    Arguments.push_back(Argv[I]);
  std::string Error;
  int Result = llvm::sys::ExecuteAndWait(Program, Arguments, std::nullopt, {},
                                         0, 0, &Error);
  if (Result == -1 && !Error.empty())
    pllvm::reportError() << Error << '\n';
  return Result;
}

int main(int argc, char **argv) {
  llvm::InitLLVM Init(argc, argv);
  llvm::setBugReportMsg(
      "PLEASE submit a bug report to https://github.com/dtcxzyw/pllvm/issues "
      "and include the crash backtrace and instructions to reproduce the "
      "bug.\n");
  configureLibrarySource(argv[0]);
  llvm::StringRef Command =
      argc > 1 ? llvm::StringRef(argv[1]) : llvm::StringRef();
  if (isPackageCommand(Command))
    return runPackageCommand(argc, argv);
  if (Command == "compile") {
    if (argc == 2) {
      pllvm::reportError() << "compile requires an input file\n";
      return 1;
    }
    llvm::SmallVector<const char *, 16> Forwarded = {"--compile"};
    for (int I = 2; I < argc; ++I)
      Forwarded.push_back(argv[I]);
    auto OptionsOrErr = pllvm::Options::parse(Forwarded);
    if (!OptionsOrErr) {
      pllvm::reportError() << llvm::toString(OptionsOrErr.takeError()) << '\n';
      return 1;
    }
    return pllvm::driver::run(*OptionsOrErr);
  }
  if (Command == "demangle") {
    if (argc < 3) {
      pllvm::reportError() << "demangle requires a symbol\n";
      return 1;
    }
    llvm::outs() << pllvm::demangle(argv[2]) << '\n';
    return 0;
  }
  if (Command == "iface") {
    if (argc < 3) {
      pllvm::reportError() << "iface requires a command (dump)\n";
      return 1;
    }
    if (llvm::StringRef(argv[2]) != "dump") {
      pllvm::reportError() << "unknown iface command '" << argv[2] << "'\n";
      return 1;
    }
    if (argc < 4) {
      pllvm::reportError() << "iface dump requires a module path\n";
      return 1;
    }
    llvm::SmallVector<const char *, 16> Forwarded = {"--iface", "dump",
                                                     argv[3]};
    for (int I = 4; I < argc; ++I)
      Forwarded.push_back(argv[I]);
    auto OptionsOrErr = pllvm::Options::parse(Forwarded);
    if (!OptionsOrErr) {
      pllvm::reportError() << llvm::toString(OptionsOrErr.takeError()) << '\n';
      return 1;
    }
    return pllvm::driver::run(*OptionsOrErr);
  }
  if (Command == "pgo") {
    if (argc < 3) {
      pllvm::reportError() << "pgo requires a command (merge or show)\n";
      return 1;
    }
    llvm::SmallVector<const char *, 16> Forwarded = {"--pgo", argv[2]};
    for (int I = 3; I < argc; ++I)
      Forwarded.push_back(argv[I]);
    auto OptionsOrErr = pllvm::Options::parse(Forwarded);
    if (!OptionsOrErr) {
      pllvm::reportError() << llvm::toString(OptionsOrErr.takeError()) << '\n';
      return 1;
    }
    return pllvm::driver::run(*OptionsOrErr);
  }

  llvm::SmallVector<const char *, 32> Args;
  Args.reserve(static_cast<size_t>(argc));
  for (int I = 1; I < argc; ++I)
    Args.push_back(argv[I]);

  auto OptionsOrErr = pllvm::Options::parse(Args);
  if (!OptionsOrErr) {
    pllvm::reportError() << llvm::toString(OptionsOrErr.takeError()) << '\n';
    return 1;
  }
  pllvm::Options Options = std::move(*OptionsOrErr);

  if (Options.Version) {
    llvm::outs() << "pllvm version " << pllvm::version() << '\n';
    return 0;
  }
  if (Options.Help || Options.HelpHidden) {
    pllvm::printOptionsHelp(llvm::outs(), Options.HelpHidden);
    return 0;
  }

  return pllvm::driver::run(Options);
}
