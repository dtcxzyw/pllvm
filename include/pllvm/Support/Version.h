// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SUPPORT_VERSION_H
#define PLLVM_SUPPORT_VERSION_H

#include <string_view>

namespace pllvm {

std::string_view version();

/// Returns the full linked-toolchain version, including nightly commit
/// metadata when the toolchain provides it.
std::string_view llvmVersionFull();

} // namespace pllvm

#endif // PLLVM_SUPPORT_VERSION_H
