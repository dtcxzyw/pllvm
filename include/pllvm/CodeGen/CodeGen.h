// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_CODEGEN_CODEGEN_H
#define PLLVM_CODEGEN_CODEGEN_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"
#include "llvm/Target/TargetMachine.h"

#include <memory>
#include <string>

using namespace llvm;

namespace pllvm::codegen {

/// Target description shared by module emission and function attributes.
struct TargetSettings {
  /// Target triple. Empty selects the host triple.
  std::string Triple;
  std::string CPU;
  std::string Features;
  std::string TuneCPU;
  /// "", "none", "zlib", or "zstd".
  std::string DebugCompression;
  /// File name recorded in split-DWARF compile units. Empty derives the name
  /// from the emitted object path.
  std::string SplitDwarfFile;
  /// Minimum macOS deployment target. Empty keeps the driver default.
  std::string DeploymentTarget;
};

/// Output format for writeModule.
enum class OutputKind {
  Object,
  Assembly,
  Bitcode,
  LLVMText,
};

struct EmissionSettings {
  TargetSettings Target;
  OutputKind Kind = OutputKind::Object;
  CodeGenOptLevel OptLevel = CodeGenOptLevel::None;
  bool StripDebugInfo = false;
  bool SplitDwarf = false;
  /// Destination of the .dwo file. Empty derives it from the object path.
  std::string SplitDwarfOutput;
  /// Emit object and assembly files through the clang driver.
  bool UseClangDriver = false;
  bool Verbose = false;
  bool PgoGenerate = false;
  bool PgoContextSensitive = false;
  std::string PgoUse;
  std::string PgoSample;
  std::string DwarfVersion;
  bool DebugInfo = false;
  bool DebugLineTablesOnly = false;
  bool DebugCodeView = false;
  SmallVector<std::string, 0> Sanitizers;
  /// clang optimization remark selectors, passed through unchanged.
  SmallVector<std::string, 0> RpassRemarks;
  SmallVector<std::string, 0> RpassMissedRemarks;
  SmallVector<std::string, 0> RpassAnalysisRemarks;
  SmallVector<std::string, 0> RemarkGroups;
  bool SaveOptimizationRecord = false;
  bool DiagnosticsShowHotness = false;
  bool OptimizationRecordFormatSet = false;
  std::string OptimizationRecordFormat;
  std::string OptimizationRecordFile;
  std::string OptimizationRecordPasses;
};

/// How linkExecutable invokes clang.
enum class LinkDriver {
  /// Use the in-process clang driver and fall back to a subprocess when the
  /// driver cannot build a compilation.
  Auto,
  /// Require the in-process clang driver.
  InProcess,
  /// Always run clang as a subprocess.
  Subprocess,
};

struct LinkSettings {
  std::string Triple;
  /// Link a shared library instead of an executable. On Windows the linker
  /// also writes an import library next to the output.
  bool Shared = false;
  /// Windows subsystem: "console", "windows", or empty for the driver default.
  std::string Subsystem;
  /// Windows entry point symbol. Empty lets the linker choose, which is right
  /// for the C runtime's default entry points.
  std::string EntryPoint;
  /// Emit debug information and, on Darwin, a .dSYM bundle.
  bool DebugInfo = false;
  /// Minimum macOS deployment target. Empty keeps the driver default.
  std::string DeploymentTarget;
  /// Runtime search paths for the linked binary.
  ArrayRef<std::string> RPaths;
  /// "", "thin", or "full". Empty disables LTO.
  std::string LTO;
  /// "", "debug", or "all". Empty keeps all symbols.
  std::string Strip;
  bool PgoGenerate = false;
  bool PgoContextSensitive = false;
  bool Verbose = false;
  LinkDriver Driver = LinkDriver::Auto;
  ArrayRef<std::string> ExtraObjects;
  ArrayRef<std::string> Libraries;
  ArrayRef<std::string> SearchPaths;
  ArrayRef<std::string> LinkArgs;
  ArrayRef<std::string> Sanitizers;
  bool Freestanding = false;
  /// Link-time remark options for LTO.
  ArrayRef<std::string> RpassRemarks;
  ArrayRef<std::string> RpassMissedRemarks;
  ArrayRef<std::string> RpassAnalysisRemarks;
  ArrayRef<std::string> RemarkGroups;
  bool SaveOptimizationRecord = false;
  bool DiagnosticsShowHotness = false;
  bool OptimizationRecordFormatSet = false;
  std::string OptimizationRecordFormat;
  std::string OptimizationRecordFile;
  std::string OptimizationRecordPasses;
};

/// Registers all target backends. Idempotent and thread-safe after the first
/// call.
void initializeTargets();

/// Maps an optimization spelling ("0".."3", "s", "z", empty) to LLVM's
/// code-generation level.
CodeGenOptLevel parseOptimizationLevel(StringRef Level);

/// Returns the canonical spelling of a target triple. macOS targets use the
/// macosx spelling that the clang driver expects, so emitting and linking do
/// not produce an override-module warning.
std::string canonicalizeTriple(StringRef Triple);

/// Returns Triple with its macOS deployment target set to Version. The caller
/// must pass a Darwin triple; Version is formatted as part of the OS component.
std::string withDeploymentTarget(StringRef Triple, StringRef Version);

/// Creates a target machine for settings, or reports an unsupported triple,
/// CPU, feature set, or debug compression mode.
Expected<std::unique_ptr<TargetMachine>>
createTargetMachine(const TargetSettings &Settings, CodeGenOptLevel Level);

/// Applies target-cpu, target-features, and tune-cpu attributes to every
/// function in module.
void applyTargetAttributes(llvm::Module &Module,
                           const TargetSettings &Settings);

/// Verifies a module and formats every verifier diagnostic into the error.
llvm::Error verifyModule(llvm::Module &Module);

/// Writes module in the requested format. Object and assembly emission verify
/// the module first, set the target triple and data layout, and honor strip,
/// split-DWARF, and compression settings.
llvm::Error writeModule(llvm::Module &Module, StringRef Output,
                        const EmissionSettings &Settings);

/// Links a source module into destination. destination keeps its identity and
/// source is consumed.
llvm::Error linkModule(std::unique_ptr<llvm::Module> Source,
                       llvm::Module &Destination);

/// Splits module into at most units partitions and calls emit for each. Emit
/// must return an error to abort. Code-generation units below two emit the
/// module unchanged.
llvm::Error emitCodeGenUnits(llvm::Module &Module, unsigned Units,
                             function_ref<llvm::Error(llvm::Module &)> Emit);

/// Links objects, extra objects, and libraries into an executable with clang.
/// The in-process clang driver is used by default; tools::subprocess is used
/// when the in-process driver cannot build a compilation.
llvm::Error linkExecutable(ArrayRef<std::string> Objects, StringRef Output,
                           const LinkSettings &Settings);

/// Writes objects into a static library archive for the target identified by
/// Triple. An empty triple selects the host.
llvm::Error writeStaticArchive(ArrayRef<std::string> Objects, StringRef Output,
                               StringRef Triple);

} // namespace pllvm::codegen

#endif // PLLVM_CODEGEN_CODEGEN_H
