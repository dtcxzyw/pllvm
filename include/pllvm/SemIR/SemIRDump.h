// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SEMIR_SEMIRDUMP_H
#define PLLVM_SEMIR_SEMIRDUMP_H

#include "pllvm/SemIR/SemIR.h"
#include "llvm/Support/raw_ostream.h"

namespace pllvm {
namespace semir {

/// Prints a stable textual summary of SemIR for debugging and tests.
void dumpSemIR(const Module &module, llvm::raw_ostream &os);

} // namespace semir
} // namespace pllvm

#endif // PLLVM_SEMIR_SEMIRDUMP_H
