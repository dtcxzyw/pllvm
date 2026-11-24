// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Version.h"

namespace pllvm {

namespace {

// Dialect constructs that are version-gated. The list records the dialect
// line that introduced each spelling so a compiler built against an older
// LLVM can report the required version instead of failing in lowering.
constexpr DialectFeature DialectFeatures[] = {
    {"dead_on_return", 24, false}, {"denormal_fpenv", 24, false},
    {"nofpclass", 24, false},      {"captures", 24, false},
    {"initializes", 24, false},    {"range", 24, false},
    {"memory", 24, false},         {"uwtable", 24, false},
    {"allocsize", 24, false},      {"allockind", 24, false},
    {"allocptr", 24, false},       {"vscale_range", 24, false},
    {"byref", 24, false},          {"preallocated", 24, false},
    {"inalloca", 24, false},       {"elementtype", 24, false},
    {"c_struct", 24, false},       {"c_union", 24, false},
    {"c_enum", 24, false},         {"c_typedef", 24, false},
    {"c_export", 24, false},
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

const DialectFeature *findDialectFeature(llvm::StringRef Name) {
  for (const DialectFeature &Feature : DialectFeatures)
    if (Feature.Name == Name)
      return &Feature;
  return nullptr;
}

bool dialectFeatureAvailable(llvm::StringRef Name, unsigned LinkedMajor,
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
