// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_DRIVER_LIBRARY_H
#define PLLVM_DRIVER_LIBRARY_H

#include "llvm/ADT/StringRef.h"

#include <string>

namespace pllvm::library {

/// Whether a module path belongs to the toolchain library package. The
/// `pllvm` package is reserved for the library that ships with the compiler.
/// `pllvm.meta` is the compiler intrinsic namespace and is not a source module.
bool isLibraryModule(llvm::StringRef ModulePath);

/// Selects the root of the installed `library` tree. Modules missing from the
/// tree fall back to the sources embedded in the compiler. An empty path
/// restores the embedded sources.
void setLibraryDirectory(llvm::StringRef Directory);

/// Looks up a library module. On success, \p Source refers to the module text
/// and \p DisplayPath receives a path suitable for diagnostics. The module path
/// must satisfy isLibraryModule.
bool lookupLibrarySource(llvm::StringRef ModulePath, llvm::StringRef &Source,
                         std::string &DisplayPath);

} // namespace pllvm::library

#endif // PLLVM_DRIVER_LIBRARY_H
