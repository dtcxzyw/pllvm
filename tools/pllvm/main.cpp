// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Version.h"

#include <cstdio>
#include <string>
#include <string_view>

int main(int argc, char **argv) {
  if (argc > 1 && std::string_view(argv[1]) == "--version") {
    std::printf("pllvm version %s\n", std::string(pllvm::version()).c_str());
    return 0;
  }

  std::printf("pllvm: compiler frontend not implemented yet\n");
  return 0;
}
