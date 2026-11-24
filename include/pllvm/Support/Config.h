// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SUPPORT_CONFIG_H
#define PLLVM_SUPPORT_CONFIG_H

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"

#include <optional>
#include <string>

namespace pllvm {

/// Configuration predicates used by `#[cfg(...)]`, `meta if`, constants, and
/// static assertions. The target is fixed at construction and is never changed
/// by function-level `#[target]`.
class Config {
public:
  Config();

  void setTarget(llvm::StringRef triple);
  void setTargetFeatures(llvm::StringRef features);
  void setTargetCPU(llvm::StringRef cpu) { TargetCPU = cpu.str(); }
  void setLLVMVersion(unsigned version) { LLVMVersion = version; }
  void setLLVMVersionFull(llvm::StringRef version) {
    LLVMVersionFull = version.str();
  }
  void define(llvm::StringRef name, llvm::StringRef value = "1");

  /// Enables a package feature tested by `#[cfg(feature = "...")]`.
  void defineFeature(llvm::StringRef feature) {
    Features.push_back(feature.str());
  }

  bool has(llvm::StringRef name) const;
  std::optional<llvm::StringRef> get(llvm::StringRef name) const;

  /// Evaluates a configuration predicate expression. The grammar supports
  /// flag/cfg predicates, target and llvm_version comparisons, unary `!`,
  /// `&&`, `||`, and parentheses.
  bool evaluate(llvm::StringRef expression) const;

  llvm::StringRef getTargetTriple() const { return TargetTriple; }
  llvm::StringRef getArch() const { return Arch; }
  llvm::StringRef getOS() const { return OS; }
  llvm::StringRef getEnvironment() const { return Environment; }
  unsigned getPointerWidth() const { return PointerWidth; }
  unsigned getLLVMVersion() const { return LLVMVersion; }
  llvm::StringRef getLLVMVersionFull() const { return LLVMVersionFull; }
  llvm::StringRef getTargetCPU() const { return TargetCPU; }

  /// Returns whether a target feature is enabled.
  bool hasTargetFeature(llvm::StringRef feature) const {
    return hasFeature(feature);
  }

private:
  bool evaluateAtom(llvm::StringRef expression) const;
  bool hasFeature(llvm::StringRef feature) const;

  llvm::StringMap<std::string> Values;
  std::string TargetTriple;
  std::string TargetCPU;
  std::string LLVMVersionFull;
  std::string Arch;
  std::string OS;
  std::string Environment;
  llvm::SmallVector<std::string, 0> Features;
  unsigned PointerWidth = 64;
  unsigned LLVMVersion = 24;
};

} // namespace pllvm

#endif // PLLVM_SUPPORT_CONFIG_H
