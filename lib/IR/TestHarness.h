// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_IR_TESTHARNESS_H
#define PLLVM_IR_TESTHARNESS_H

#include "pllvm/SemIR/SemIR.h"

#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"

using namespace llvm;

namespace pllvm {

/// Emits the registry consumed by the pllvm test harness.
///
/// The registry is an external constant array of `{ ptr, ptr, i32 }` entries
/// named `pllvm.test.registry`, with an external constant `pllvm.test.count`
/// holding the number of entries. Each test contributes its function name and
/// address; bit 0 of the flags field marks an ignored test. Referencing the
/// functions here keeps private and internal test definitions alive.
llvm::Error emitTestRegistry(const semir::Module &Module, llvm::Module &LLVM);

} // namespace pllvm

#endif // PLLVM_IR_TESTHARNESS_H
