// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SEMIR_INTERFACE_H
#define PLLVM_SEMIR_INTERFACE_H

#include "pllvm/SemIR/SemIR.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"

#include <memory>

namespace pllvm::semir {

inline constexpr unsigned InterfaceVersion = 11;

/// Writes the visible runtime interface of a module. The format is versioned
/// and records the module path, target, and configuration so stale caches can
/// be rejected before use.
void writeInterface(const Module &module, llvm::StringRef modulePath,
                    llvm::StringRef target, llvm::StringRef dataLayout,
                    llvm::StringRef configuration, llvm::raw_ostream &os);

/// Returns true when the header names the supported format and matching
/// target/configuration. A missing or mismatched cache must fall back to the
/// source.
bool interfaceIsCompatible(llvm::StringRef header, llvm::StringRef modulePath,
                           llvm::StringRef target, llvm::StringRef dataLayout,
                           llvm::StringRef configuration);

/// Parses a versioned interface into a declaration-only SemIR module.
llvm::Expected<std::unique_ptr<Module>> readInterface(llvm::StringRef text);

} // namespace pllvm::semir

#endif // PLLVM_SEMIR_INTERFACE_H
