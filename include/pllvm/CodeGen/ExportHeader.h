// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_CODEGEN_EXPORTHEADER_H
#define PLLVM_CODEGEN_EXPORTHEADER_H

#include "pllvm/SemIR/SemIR.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace pllvm {

/// Writes a deterministic C header for functions marked #[c_export].
llvm::Error writeCHeader(const semir::Module &Module, raw_ostream &Os,
                         StringRef HeaderName);

} // namespace pllvm

#endif // PLLVM_CODEGEN_EXPORTHEADER_H
