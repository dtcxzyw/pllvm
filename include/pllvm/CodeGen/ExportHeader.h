// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_CODEGEN_EXPORTHEADER_H
#define PLLVM_CODEGEN_EXPORTHEADER_H

#include "pllvm/SemIR/SemIR.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"

namespace pllvm {

/// Writes a deterministic C header for functions marked #[c_export].
llvm::Error writeCHeader(const semir::Module &module, llvm::raw_ostream &os,
                         llvm::StringRef headerName);

} // namespace pllvm

#endif // PLLVM_CODEGEN_EXPORTHEADER_H
