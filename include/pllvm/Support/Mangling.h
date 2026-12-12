// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SUPPORT_MANGLING_H
#define PLLVM_SUPPORT_MANGLING_H

#include "llvm/ADT/StringRef.h"

using namespace llvm;

namespace pllvm {

/// Version of the `_pllvm_vN_` template mangling scheme.
inline constexpr unsigned ManglingVersion = 3;

/// Prefix shared by compiler-generated template symbols.
inline constexpr StringLiteral ManglingPrefix = "_pllvm_v3_";
static_assert(ManglingVersion == 3, "update ManglingPrefix with the version");

} // namespace pllvm

#endif // PLLVM_SUPPORT_MANGLING_H
