// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Driver.h"
#include "pllvm/Driver/Options.h"
#include "pllvm/Support/Demangle.h"
#include "pllvm/Support/Version.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>
#include <string>
#include <vector>

namespace {

bool isPackageCommand(llvm::StringRef argument) {
  return argument == "new" || argument == "build" || argument == "run" ||
         argument == "add" || argument == "remove" || argument == "tree" ||
         argument == "clean" || argument == "vendor" || argument == "fetch" ||
         argument == "update" || argument == "test" || argument == "bench" ||
         argument == "check" || argument == "metadata";
}

int runPackageCommand(int argc, char **argv) {
  auto uv = llvm::sys::findProgramByName("uv");
  if (!uv) {
    llvm::errs() << "pllvm: uv is required for package commands\n";
    return 1;
  }
  llvm::SmallString<256> compilerPath;
  if (llvm::sys::fs::real_path(argv[0], compilerPath))
    compilerPath = argv[0];
  setenv("PLLVM_COMPILER", compilerPath.c_str(), 1);
  std::string pythonPath = std::string(PLLVM_SOURCE_DIR) + "/python";
  setenv("PYTHONPATH", pythonPath.c_str(), 1);

  llvm::SmallVector<llvm::StringRef, 16> arguments;
  arguments.push_back(*uv);
  arguments.push_back("run");
  arguments.push_back("--project");
  arguments.push_back(PLLVM_SOURCE_DIR);
  arguments.push_back("python");
  arguments.push_back("-m");
  arguments.push_back("pllvm_pkg");
  for (int i = 1; i < argc; ++i)
    arguments.push_back(argv[i]);
  std::string error;
  int result =
      llvm::sys::ExecuteAndWait(*uv, arguments, std::nullopt, {}, 0, 0, &error);
  if (result == -1 && !error.empty())
    llvm::errs() << "pllvm: " << error << '\n';
  return result;
}

} // namespace

int main(int argc, char **argv) {
  llvm::InitLLVM init(argc, argv);
  if (argc > 1 && isPackageCommand(argv[1]))
    return runPackageCommand(argc, argv);
  if (argc > 2 && llvm::StringRef(argv[1]) == "compile") {
    std::vector<const char *> forwarded = {"--compile"};
    for (int i = 2; i < argc; ++i)
      forwarded.push_back(argv[i]);
    auto optionsOrErr = pllvm::Options::parse(forwarded, argv[0]);
    if (!optionsOrErr) {
      llvm::errs() << llvm::toString(optionsOrErr.takeError()) << '\n';
      return 1;
    }
    return pllvm::driver::run(*optionsOrErr);
  }
  if (argc > 2 && llvm::StringRef(argv[1]) == "demangle") {
    llvm::outs() << pllvm::demangle(argv[2]) << '\n';
    return 0;
  }
  if (argc > 2 && llvm::StringRef(argv[1]) == "iface" &&
      llvm::StringRef(argv[2]) == "dump" && argc > 3) {
    std::vector<const char *> forwarded = {"--iface", "dump", argv[3]};
    for (int i = 4; i < argc; ++i)
      forwarded.push_back(argv[i]);
    auto optionsOrErr = pllvm::Options::parse(forwarded, argv[0]);
    if (!optionsOrErr) {
      llvm::errs() << llvm::toString(optionsOrErr.takeError()) << '\n';
      return 1;
    }
    return pllvm::driver::run(*optionsOrErr);
  }
  if (argc > 2 && llvm::StringRef(argv[1]) == "pgo") {
    std::vector<const char *> forwarded;
    forwarded.push_back("--pgo");
    forwarded.push_back(argv[2]);
    for (int i = 3; i < argc; ++i)
      forwarded.push_back(argv[i]);
    auto optionsOrErr = pllvm::Options::parse(forwarded, argv[0]);
    if (!optionsOrErr) {
      llvm::errs() << llvm::toString(optionsOrErr.takeError()) << '\n';
      return 1;
    }
    return pllvm::driver::run(*optionsOrErr);
  }

  std::vector<const char *> args;
  args.reserve(static_cast<size_t>(argc));
  for (int i = 1; i < argc; ++i)
    args.push_back(argv[i]);

  auto optionsOrErr = pllvm::Options::parse(args, argv[0]);
  if (!optionsOrErr) {
    llvm::errs() << llvm::toString(optionsOrErr.takeError()) << '\n';
    return 1;
  }
  pllvm::Options options = std::move(*optionsOrErr);

  if (options.Version) {
    llvm::outs() << "pllvm version " << pllvm::version() << '\n';
    return 0;
  }
  if (options.Help || options.HelpHidden) {
    pllvm::printOptionsHelp(llvm::outs(), options.HelpHidden);
    return 0;
  }

  return pllvm::driver::run(options);
}
