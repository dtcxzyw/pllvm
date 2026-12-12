// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SUPPORT_CONFIG_H
#define PLLVM_SUPPORT_CONFIG_H

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <optional>
#include <string>

using namespace llvm;

namespace pllvm {

/// Configuration predicates used by `#[cfg(...)]`, `meta if`, constants, and
/// static assertions. The target is fixed at construction and is never changed
/// by function-level `#[target]`.
class Config {
public:
  Config();

  void setTarget(StringRef Triple);
  void setTargetFeatures(StringRef Features);
  void setTargetCPU(StringRef Cpu) { TargetCPU = Cpu.str(); }
  void setLLVMVersion(unsigned Version) { LLVMVersion = Version; }
  void setLLVMVersionFull(StringRef Version) {
    LLVMVersionFull = Version.str();
  }
  void define(StringRef Name, StringRef Value = "1");

  /// Enables a package feature tested by `#[cfg(feature = "...")]`.
  void defineFeature(StringRef Feature) {
    addFeatureKey(Feature);
    if (Feature.starts_with('+'))
      addFeatureKey(Feature.drop_front());
  }

  bool has(StringRef Name) const;
  std::optional<StringRef> get(StringRef Name) const;

  /// Evaluates a configuration predicate expression. The grammar supports
  /// flag/cfg predicates, target and llvm_version comparisons, unary `!`,
  /// `&&`, `||`, and parentheses.
  ///
  /// Returns false for a malformed expression. Callers that evaluate source
  /// text should use evaluateChecked so a typo is reported instead of
  /// silently selecting the untaken branch.
  bool evaluate(StringRef Expression) const;

  /// Evaluates a configuration predicate expression and reports parse errors.
  Expected<bool> evaluateChecked(StringRef Expression) const;

  StringRef getTargetTriple() const { return TargetTriple; }
  StringRef getArch() const { return Arch; }
  StringRef getOS() const { return OS; }
  StringRef getEnvironment() const { return Environment; }
  unsigned getPointerWidth() const { return PointerWidth; }
  unsigned getLLVMVersion() const { return LLVMVersion; }
  StringRef getLLVMVersionFull() const { return LLVMVersionFull; }
  StringRef getTargetCPU() const { return TargetCPU; }

  /// Returns whether a target feature is enabled.
  bool hasTargetFeature(StringRef Feature) const { return hasFeature(Feature); }

private:
  bool evaluateAtom(StringRef Expression) const;
  bool hasFeature(StringRef Feature) const;
  void addFeatureKey(StringRef Key);

  StringMap<std::string> Values;
  std::string TargetTriple;
  std::string TargetCPU;
  std::string LLVMVersionFull;
  std::string Arch;
  std::string OS;
  std::string Environment;
  /// Feature spellings, plus the spelling without a leading '+' for each one,
  /// kept sorted for lookup. A feature and its '+' form both enable the bare
  /// name, matching the target feature lists accepted on the command line.
  SmallVector<std::string, 0> Features;
  unsigned PointerWidth = 64;
  unsigned LLVMVersion = 24;
};

} // namespace pllvm

#endif // PLLVM_SUPPORT_CONFIG_H
