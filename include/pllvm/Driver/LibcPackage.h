// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_DRIVER_LIBCPACKAGE_H
#define PLLVM_DRIVER_LIBCPACKAGE_H

#include "llvm/ADT/StringRef.h"

namespace pllvm::libc {

/// Whether a module path names an area of the bundled declaration-only libc
/// package.
bool isLibcPackage(llvm::StringRef modulePath);

/// Returns the pllvm source for a bundled libc area. The path must satisfy
/// isLibcPackage.
llvm::StringRef getLibcPackageSource(llvm::StringRef modulePath);

} // namespace pllvm::libc

#endif // PLLVM_DRIVER_LIBCPACKAGE_H
