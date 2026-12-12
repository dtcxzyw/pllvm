// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SYNTAX_ATTRIBUTES_H
#define PLLVM_SYNTAX_ATTRIBUTES_H

#include "llvm/ADT/StringRef.h"

using namespace llvm;

namespace pllvm {

/// Returns whether spelling names an LLVM IR attribute accepted by pllvm's
/// frontend, including enum, type, integer, and string attributes.
bool isKnownAttributeName(StringRef Spelling);

} // namespace pllvm

#endif // PLLVM_SYNTAX_ATTRIBUTES_H
