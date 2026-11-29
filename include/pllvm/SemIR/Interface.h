// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SEMIR_INTERFACE_H
#define PLLVM_SEMIR_INTERFACE_H

#include "pllvm/SemIR/SemIR.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"

#include <memory>

namespace pllvm::semir {

inline constexpr unsigned InterfaceVersion = 12;

/// Writes the visible runtime interface of a module. The format is versioned
/// and records the module path, target, and configuration so stale caches can
/// be rejected before use.
void writeInterface(const Module &Module, llvm::StringRef ModulePath,
                    llvm::StringRef Target, llvm::StringRef DataLayout,
                    llvm::StringRef Configuration, llvm::raw_ostream &Os);

/// Returns true when the header names the supported format and matching
/// target/configuration. A missing or mismatched cache must fall back to the
/// source.
/// Returns whether an interface header is usable by a module built with the
/// given target and configuration. Cache entries are configuration-specific;
/// explicitly supplied interfaces only need a matching format, module, target,
/// data layout, LLVM major, and mangling version.
bool interfaceIsCompatible(llvm::StringRef Header, llvm::StringRef ModulePath,
                           llvm::StringRef Target, llvm::StringRef DataLayout,
                           llvm::StringRef Configuration,
                           bool RequireConfiguration = true);

/// Parses a versioned interface into a declaration-only SemIR module.
llvm::Expected<std::unique_ptr<Module>> readInterface(llvm::StringRef Text);

} // namespace pllvm::semir

#endif // PLLVM_SEMIR_INTERFACE_H
