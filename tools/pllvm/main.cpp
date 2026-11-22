// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Driver.h"
#include "pllvm/Driver/Options.h"
#include "pllvm/Support/Version.h"

#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/raw_ostream.h"

#include <vector>

int main(int argc, char **argv) {
  llvm::InitLLVM init(argc, argv);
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
