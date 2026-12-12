// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_IR_IR_H
#define PLLVM_IR_IR_H

#include "pllvm/SemIR/SemIR.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"

#include <memory>
#include <string>

using namespace llvm;

namespace pllvm {

class DiagnosticEngine;

struct LoweringOptions {
  std::string TargetTriple;
  std::string TargetCPU;
  std::string DataLayout;
  std::string ModuleName;
  std::string SourceFilename;
  std::string TargetFeatures;
  std::string TuneCPU;
  bool DebugInfo = false;
  bool DebugLineTablesOnly = false;
  bool DebugPubnames = false;
  bool DebugCodeView = false;
  bool SplitDwarf = false;
  std::string DebugCompilationDir;
  std::string SplitDwarfFile;
  unsigned DwarfVersion = 4;
  bool DefaultNounwind = false;
  bool DefaultNoundef = false;
  uint16_t DefaultFastMathFlags = 0;
  /// When set, verification and lowering failures are reported through this
  /// engine with the source location of the failing function or instruction.
  DiagnosticEngine *Diagnostics = nullptr;
  SourceManager *Sources = nullptr;
  /// When set, write the unverified module to this path before returning a
  /// lowering or verification error.
  std::string EmitIROnError;
};

/// Lowers SemIR to LLVM IR. The returned module is verified.
Expected<std::unique_ptr<llvm::Module>>
lowerToLLVM(semir::Module &Module, LLVMContext &Context,
            const LoweringOptions &Options);

} // namespace pllvm

#endif // PLLVM_IR_IR_H
