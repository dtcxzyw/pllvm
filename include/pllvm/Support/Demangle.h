// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SUPPORT_DEMANGLE_H
#define PLLVM_SUPPORT_DEMANGLE_H

#include "llvm/ADT/StringRef.h"
#include <string>

using namespace llvm;

namespace pllvm {

/// Demangles a compiler-generated `_pllvm_v1_...` template symbol. Other
/// symbols are returned unchanged.
std::string demangle(StringRef Symbol);

} // namespace pllvm

#endif // PLLVM_SUPPORT_DEMANGLE_H
