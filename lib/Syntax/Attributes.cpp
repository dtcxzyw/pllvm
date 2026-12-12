// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Syntax/Attributes.h"

#include "llvm/ADT/StringSwitch.h"
#include "llvm/IR/Attributes.h"

using namespace llvm;

namespace pllvm {

bool isKnownAttributeName(StringRef Spelling) {
  if (llvm::Attribute::getAttrKindFromName(Spelling) != llvm::Attribute::None)
    return true;
  return StringSwitch<bool>(Spelling)
      .Cases({"inaccessiblememonly", "inaccessiblemem_or_argmemonly",
              "may_unwind", "maybe_undef", "no_default_attributes", "norewrite",
              "frame-pointer", "stack-protector", "target-cpu",
              "target-features", "tune-cpu", "no-profile",
              // Spellings from newer LLVM releases are recognized so Sema can
              // diagnose them against the linked version instead of dropping
              // them as unknown tokens.
              "nofreeobj", "likely_module_local", "sanitize_concurrency"},
             true)
      .Default(false);
}

} // namespace pllvm
