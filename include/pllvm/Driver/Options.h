// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_DRIVER_OPTIONS_H
#define PLLVM_DRIVER_OPTIONS_H

#include "pllvm/Support/Color.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <cstdint>
#include <limits>
#include <string>

namespace pllvm {

/// Parsed command-line options. The parser is generated from Options.td by
/// llvm-tblgen -gen-opt-parser-defs; no ad hoc cl::opt globals are used.
struct Options {
  bool Help = false;
  bool HelpHidden = false;
  bool Version = false;
  bool Compile = false;
  bool Demangle = false;
  bool EmitLLVM = false;
  bool EmitLLVMText = false;
  bool KeepIR = false;
  bool DumpParseTree = false;
  bool DumpSemIR = false;
  bool EmitAsm = false;
  bool EmitObj = false;
  bool Shared = false;
  bool StaticLib = false;
  bool Check = false;
  bool Test = false;
  bool Ubi = false;
  bool UbiDeterministic = false;
  bool EmitHeader = false;
  bool NoEmitHeader = false;
  bool Freestanding = false;
  bool DebugInfo = false;
  bool DebugLineTablesOnly = false;
  bool SplitDwarf = false;
  bool DebugPubnames = false;
  bool DebugCodeView = false;
  std::string DebugCompression;
  std::string DebugCompilationDir;
  bool DefaultNounwind = false;
  bool DefaultNoundef = false;
  unsigned TemplateDepth = 256;
  uint64_t UbiMaxMem = std::numeric_limits<uint64_t>::max();
  uint32_t UbiMaxSteps = 0;
  uint32_t UbiSeed = 0;
  bool PgoGenerate = false;
  bool PgoContextSensitive = false;
  bool SaveOptimizationRecord = false;
  bool DiagnosticsShowHotness = false;
  bool OptimizationRecordFormatSet = false;
  bool Verbose = false;
  bool WarnExtra = false;
  bool EmitHeaderFlag = false;
  ColorMode Color = ColorMode::Auto;

  std::string ErrorFormat = "human";
  std::string Output;
  std::string Target;
  std::string TargetCPU;
  std::string TargetFeatures;
  std::string TuneCPU;
  std::string ModulePath;
  std::string Dialect;
  std::string OptLevel;
  std::string CodegenUnits;
  std::string LTO;
  std::string Strip;
  std::string DwarfVersion;
  std::string SplitDwarfKind;
  std::string DefaultFastMath;
  std::string PgoUse;
  std::string PgoSample;
  std::string PgoKind;
  std::string Subsystem;
  std::string DeploymentTarget;
  std::string OptimizationRecordFile;
  std::string OptimizationRecordPasses;
  std::string OptimizationRecordFormat;
  llvm::SmallVector<std::string, 0> RpassRemarks;
  llvm::SmallVector<std::string, 0> RpassMissedRemarks;
  llvm::SmallVector<std::string, 0> RpassAnalysisRemarks;
  llvm::SmallVector<std::string, 0> RemarkGroups;
  std::string UbiArgv0;
  std::string UbiEntry = "main";
  std::string Iface;
  std::string Pgo;
  std::string CStandard;
  llvm::SmallVector<std::string, 0> LinkLibraries;
  llvm::SmallVector<std::string, 0> LinkObjects;
  llvm::SmallVector<std::string, 0> LinkSearchPaths;
  llvm::SmallVector<std::string, 0> LinkArgs;
  llvm::SmallVector<std::string, 0> RPaths;
  std::string EmitHeaderPath;
  std::string EmitHeaderDir;
  std::string EmitInterfacePath;
  std::string EmitIROnErrorPath;
  std::string CacheDir;
  llvm::SmallVector<std::string, 0> Inputs;
  llvm::SmallVector<std::string, 0> SearchPaths;
  llvm::SmallVector<std::string, 0> SystemSearchPaths;
  llvm::SmallVector<std::string, 0> CFG;
  llvm::SmallVector<std::string, 0> Sanitizers;
  llvm::SmallVector<std::string, 0> Packages;
  llvm::SmallVector<std::string, 0> ModuleRoots;
  llvm::SmallVector<std::string, 0> CDefines;
  llvm::SmallVector<std::string, 0> CIncludePaths;
  llvm::SmallVector<std::string, 0> PathRemaps;
  llvm::SmallVector<std::string, 0> RunArgs;

  static llvm::Expected<Options> parse(llvm::ArrayRef<const char *> Args);
};

/// Prints the generated help text for the option table.
void printOptionsHelp(llvm::raw_ostream &Os, bool ShowHidden);

} // namespace pllvm

#endif // PLLVM_DRIVER_OPTIONS_H
