// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_UBI_RUNTIME_H
#define PLLVM_LIB_UBI_RUNTIME_H

#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"

using namespace llvm;

namespace pllvm::ubi {

/// Replaces declarations of qsort, bsearch, and atexit with guest-side
/// definitions before interpretation. The definitions call comparator and
/// handler function pointers from guest code, which the host callback layer
/// cannot do.
void installRuntime(Module &M, Function &Entry);

} // namespace pllvm::ubi

#endif // PLLVM_LIB_UBI_RUNTIME_H
