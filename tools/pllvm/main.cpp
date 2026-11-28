// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Driver.h"
#include "pllvm/Driver/Options.h"
#include "pllvm/Support/Demangle.h"
#include "pllvm/Support/Version.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>
#include <string>

static bool isPackageCommand(llvm::StringRef Argument) {
  return Argument == "new" || Argument == "build" || Argument == "run" ||
         Argument == "add" || Argument == "remove" || Argument == "tree" ||
         Argument == "clean" || Argument == "vendor" || Argument == "fetch" ||
         Argument == "update" || Argument == "test" || Argument == "bench" ||
         Argument == "check" || Argument == "metadata" || Argument == "export";
}

static void setEnvVar(const char *Name, llvm::StringRef Value) {
#ifdef _WIN32
  (void)_putenv_s(Name, Value.str().c_str());
#else
  (void)setenv(Name, Value.str().c_str(), 1);
#endif
}

static int runPackageCommand(int Argc, char **Argv) {
  auto Uv = llvm::sys::findProgramByName("uv");
  if (!Uv) {
    llvm::errs() << "pllvm: uv is required for package commands\n";
    return 1;
  }
  llvm::SmallString<256> CompilerPath;
  if (llvm::sys::fs::real_path(Argv[0], CompilerPath))
    CompilerPath = Argv[0];
  setEnvVar("PLLVM_COMPILER", CompilerPath);
  std::string PythonPath = std::string(PLLVM_SOURCE_DIR) + "/python";
  setEnvVar("PYTHONPATH", PythonPath);

  llvm::SmallVector<llvm::StringRef, 16> Arguments;
  Arguments.push_back(*Uv);
  Arguments.push_back("run");
  Arguments.push_back("--project");
  Arguments.push_back(PLLVM_SOURCE_DIR);
  Arguments.push_back("python");
  Arguments.push_back("-m");
  Arguments.push_back("pllvm_pkg");
  for (int I = 1; I < Argc; ++I)
    Arguments.push_back(Argv[I]);
  std::string Error;
  int Result =
      llvm::sys::ExecuteAndWait(*Uv, Arguments, std::nullopt, {}, 0, 0, &Error);
  if (Result == -1 && !Error.empty())
    llvm::errs() << "pllvm: " << Error << '\n';
  return Result;
}

int main(int argc, char **argv) {
  llvm::InitLLVM Init(argc, argv);
  llvm::StringRef Command =
      argc > 1 ? llvm::StringRef(argv[1]) : llvm::StringRef();
  if (isPackageCommand(Command))
    return runPackageCommand(argc, argv);
  if (Command == "compile") {
    if (argc == 2) {
      llvm::errs() << "pllvm: compile requires an input file\n";
      return 1;
    }
    llvm::SmallVector<const char *, 16> Forwarded = {"--compile"};
    for (int I = 2; I < argc; ++I)
      Forwarded.push_back(argv[I]);
    auto OptionsOrErr = pllvm::Options::parse(Forwarded, argv[0]);
    if (!OptionsOrErr) {
      llvm::errs() << llvm::toString(OptionsOrErr.takeError()) << '\n';
      return 1;
    }
    return pllvm::driver::run(*OptionsOrErr);
  }
  if (Command == "demangle") {
    if (argc < 3) {
      llvm::errs() << "pllvm: demangle requires a symbol\n";
      return 1;
    }
    llvm::outs() << pllvm::demangle(argv[2]) << '\n';
    return 0;
  }
  if (Command == "iface") {
    if (argc < 3) {
      llvm::errs() << "pllvm: iface requires a command (dump)\n";
      return 1;
    }
    if (llvm::StringRef(argv[2]) != "dump") {
      llvm::errs() << "pllvm: unknown iface command '" << argv[2] << "'\n";
      return 1;
    }
    if (argc < 4) {
      llvm::errs() << "pllvm: iface dump requires a module path\n";
      return 1;
    }
    llvm::SmallVector<const char *, 16> Forwarded = {"--iface", "dump",
                                                     argv[3]};
    for (int I = 4; I < argc; ++I)
      Forwarded.push_back(argv[I]);
    auto OptionsOrErr = pllvm::Options::parse(Forwarded, argv[0]);
    if (!OptionsOrErr) {
      llvm::errs() << llvm::toString(OptionsOrErr.takeError()) << '\n';
      return 1;
    }
    return pllvm::driver::run(*OptionsOrErr);
  }
  if (Command == "pgo") {
    if (argc < 3) {
      llvm::errs() << "pllvm: pgo requires a command (merge or show)\n";
      return 1;
    }
    llvm::SmallVector<const char *, 16> Forwarded = {"--pgo", argv[2]};
    for (int I = 3; I < argc; ++I)
      Forwarded.push_back(argv[I]);
    auto OptionsOrErr = pllvm::Options::parse(Forwarded, argv[0]);
    if (!OptionsOrErr) {
      llvm::errs() << llvm::toString(OptionsOrErr.takeError()) << '\n';
      return 1;
    }
    return pllvm::driver::run(*OptionsOrErr);
  }

  llvm::SmallVector<const char *, 32> Args;
  Args.reserve(static_cast<size_t>(argc));
  for (int I = 1; I < argc; ++I)
    Args.push_back(argv[I]);

  auto OptionsOrErr = pllvm::Options::parse(Args, argv[0]);
  if (!OptionsOrErr) {
    llvm::errs() << llvm::toString(OptionsOrErr.takeError()) << '\n';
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
