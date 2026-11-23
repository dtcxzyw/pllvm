// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Version.h"

namespace pllvm {

std::string_view version() { return PLLVM_VERSION; }

std::string_view llvmVersionFull() { return PLLVM_LLVM_VERSION_FULL; }

} // namespace pllvm
