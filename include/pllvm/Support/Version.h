// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SUPPORT_VERSION_H
#define PLLVM_SUPPORT_VERSION_H

#include "llvm/ADT/StringRef.h"

#include <string_view>

using namespace llvm;

namespace pllvm {

std::string_view version();

/// Returns the full linked-toolchain version, including nightly commit
/// metadata when the toolchain provides it.
std::string_view llvmVersionFull();

/// Release and nightly channels differ in which dialect constructs are
/// available. Release lines are frozen at the LLVM release branch.
enum class Channel : uint8_t { Release, Nightly };

Channel channel();
std::string_view channelName();
unsigned releaseLine();

/// A dialect construct that the compiler can gate on the linked LLVM version.
struct DialectFeature {
  StringRef Name;
  unsigned RequiredMajor = 24;
  bool NightlyOnly = false;
};

/// Returns the version information for a dialect construct, or null when the
/// spelling is a generic LLVM attribute or not version-gated.
const DialectFeature *findDialectFeature(StringRef Name);

/// Returns whether a construct is available in the linked toolchain.
bool dialectFeatureAvailable(StringRef Name, unsigned LinkedMajor,
                             Channel LinkedChannel);

} // namespace pllvm

#endif // PLLVM_SUPPORT_VERSION_H
