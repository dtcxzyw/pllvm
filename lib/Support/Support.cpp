// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Version.h"

using namespace llvm;

namespace pllvm {

namespace {

// Dialect constructs that are version-gated. The list records the dialect
// line that introduced each spelling so a compiler built against an older
// LLVM can report the required version instead of failing in lowering.
constexpr DialectFeature DialectFeatures[] = {
    {"dead_on_return", 23, false},
    {"denormal_fpenv", 23, false},
    {"nofpclass", 23, false},
    {"captures", 23, false},
    {"initializes", 23, false},
    {"range", 23, false},
    {"memory", 23, false},
    {"uwtable", 23, false},
    {"allocsize", 23, false},
    {"allockind", 23, false},
    {"allocptr", 23, false},
    {"vscale_range", 23, false},
    {"byref", 23, false},
    {"preallocated", 23, false},
    {"inalloca", 23, false},
    {"elementtype", 23, false},
    {"nofreeobj", 24, false},
    {"likely_module_local", 24, false},
    {"sanitize_concurrency", 24, false},
    {"c_struct", 23, false},
    {"c_union", 23, false},
    {"c_enum", 23, false},
    {"c_typedef", 23, false},
    {"c_export", 23, false},
};

} // namespace

std::string_view version() { return PLLVM_VERSION; }

std::string_view llvmVersionFull() { return PLLVM_LLVM_VERSION_FULL; }

Channel channel() {
#if PLLVM_CHANNEL_NIGHTLY
  return Channel::Nightly;
#else
  return Channel::Release;
#endif
}

std::string_view channelName() {
  return channel() == Channel::Nightly ? "nightly" : "release";
}

unsigned releaseLine() { return PLLVM_RELEASE_LINE; }

const DialectFeature *findDialectFeature(StringRef Name) {
  for (const DialectFeature &Feature : DialectFeatures)
    if (Feature.Name == Name)
      return &Feature;
  return nullptr;
}

bool dialectFeatureAvailable(StringRef Name, unsigned LinkedMajor,
                             Channel LinkedChannel) {
  const DialectFeature *Feature = findDialectFeature(Name);
  if (!Feature)
    return true;
  if (LinkedMajor < Feature->RequiredMajor)
    return false;
  if (LinkedChannel == Channel::Release && Feature->NightlyOnly)
    return false;
  return true;
}

} // namespace pllvm
