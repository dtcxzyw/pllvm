// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_DRIVER_DRIVER_H
#define PLLVM_DRIVER_DRIVER_H

#include "pllvm/Driver/Options.h"

namespace pllvm::driver {

/// Runs the compiler driver. Returns the process exit code.
int run(const Options &Options);

} // namespace pllvm::driver

#endif // PLLVM_DRIVER_DRIVER_H
