// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_DRIVER_DRIVERINTERNAL_H
#define PLLVM_LIB_DRIVER_DRIVERINTERNAL_H

#include "pllvm/CodeGen/CodeGen.h"
#include "pllvm/Driver/Options.h"
#include "pllvm/Meta/Definitions.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/SemIR/Interface.h"
#include "pllvm/Support/Config.h"
#include "pllvm/Syntax/TokenizedBuffer.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Remarks/RemarkFormat.h"
#include "llvm/Support/Error.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace pllvm::driver {

/// One importC statement's header set. Each statement is parsed as its own
/// translation unit, so the cache fingerprint must be computed per set rather
/// than over every header imported by the module.
using CHeaderSet = llvm::SmallVector<std::string, 2>;

void collectImportCHeaders(const ParsedFile &Parsed,
                           llvm::SmallVectorImpl<CHeaderSet> &HeaderSets);

/// The source file and prebuilt interface selected for a module path.
struct ResolvedSource {
  std::string Canonical;
  std::string InterfacePath;
};

/// The probe result for one import statement.
struct ImportResolution {
  std::string Path;
  std::string ModulePath;
  std::string AmbiguousWith;
};

struct ImportSpec {
  SourceLocation Location;
  SourceRange Range;
  std::string Path;
  std::string Alias;
  /// Filled by the probe phase so a reused parse need not resolve again.
  std::string ResolvedPath;
  std::string ResolvedModulePath;
  std::string AmbiguousWith;
  llvm::SmallVector<std::pair<std::string, std::string>, 0> Selected;
  llvm::SmallVector<SourceRange, 0> SelectedRanges;
  bool Glob = false;
};

/// A compiled module and the inputs and artifacts that belong to it.
struct ModuleUnit {
  std::string Path;
  std::string ModulePath;
  std::unique_ptr<semir::Module> Interface;
  std::unique_ptr<MetaExports> CompileTimeExports;
  std::unique_ptr<llvm::Module> LLVM;
  std::string ObjectPath;
  std::string SplitDwarfName;
  bool InProgress = false;
  bool Compiled = false;
  uint64_t CacheHash = 0;
  std::unique_ptr<ParsedFile> Parsed;
  llvm::SmallVector<std::unique_ptr<TokenizedBuffer>, 0> MetaBuffers;
  /// The unit was loaded from a prebuilt interface rather than source.
  bool FromInterface = false;
};

/// Resolves module identities to source files. A resolver is created per
/// invocation and remembers canonical paths so repeated probes of the same
/// module skip the filesystem.
class ModuleResolver {
public:
  explicit ModuleResolver(const Options &Options);

  ModuleResolver(const ModuleResolver &) = delete;
  ModuleResolver &operator=(const ModuleResolver &) = delete;

  /// The canonical source path and, when the path names a prebuilt interface,
  /// the interface file to read instead of the source.
  const ResolvedSource &resolveSource(llvm::StringRef Path);

  /// Resolves an import statement against the hierarchical module roots,
  /// package mappings, search paths, and finally the importer directory.
  ImportResolution resolveImport(llvm::StringRef Importer,
                                 llvm::StringRef ModulePath,
                                 llvm::StringRef LocalPath) const;

  bool isMappedPackage(llvm::StringRef Name) const;

  /// The package that owns a module, or empty when it does not belong to one.
  llvm::StringRef packageNameFor(llvm::StringRef ModulePath,
                                 llvm::StringRef Canonical) const;

private:
  struct PackageRoot {
    llvm::StringRef Path;
    /// realpath of Path, or empty when it cannot be resolved.
    mutable std::string ResolvedPath;
    mutable bool Resolved = false;
  };

  /// Derives the module path of a file below a hierarchical root. Returns an
  /// empty string when the file lies outside the root or has an invalid
  /// relative path.
  std::string modulePathForFile(llvm::StringRef RootName,
                                llvm::StringRef RootPath,
                                llvm::StringRef File) const;

  const Options &Options;
  llvm::StringMap<ResolvedSource> ResolvedSources;
  llvm::StringMap<llvm::SmallVector<PackageRoot, 1>> Packages;
  llvm::StringMap<llvm::SmallVector<PackageRoot, 2>> ModuleRoots;
};

/// The target triple, feature set, and module configuration shared by every
/// module in one invocation.
class TargetConfiguration {
public:
  explicit TargetConfiguration(const Options &Options);

  TargetConfiguration(const TargetConfiguration &) = delete;
  TargetConfiguration &operator=(const TargetConfiguration &) = delete;

  /// The explicit target triple or the host triple when none was requested.
  llvm::StringRef triple() const;

  /// The feature set after the target expands implied features.
  llvm::StringRef expandedFeatures() const;

  /// The configuration used for conditional compilation and cache keys.
  const Config &moduleConfig() const;

  unsigned dwarfVersion() const;
  uint16_t defaultFastMathFlags() const;

  /// Initializes the target backends and creates the data layout of the
  /// requested target and optimization level.
  llvm::Expected<std::string> dataLayout() const;

private:
  const Options &Options;
  mutable std::string TargetTripleCache;
  mutable std::string ExpandedFeaturesCache;
  mutable std::optional<Config> ModuleConfigCache;
  mutable unsigned DwarfVersionCache = 4;
  mutable uint16_t DefaultFastMathFlagsCache = 0;
  mutable bool TargetTripleReady = false;
  mutable bool ExpandedFeaturesReady = false;
  mutable bool ModuleConfigReady = false;
  mutable bool DwarfVersionReady = false;
  mutable bool DefaultFastMathFlagsReady = false;
};

/// The on-disk interface and object cache for one invocation. The cache key
/// covers the target, data layout, and module configuration so entries from a
/// different invocation are never reused.
class ModuleCache {
public:
  struct CachedInterface {
    std::unique_ptr<semir::Module> Module;
    /// Object file that accompanies the interface, empty for interface-only
    /// builds.
    std::string ObjectPath;
  };

  ModuleCache(const Options &Options, llvm::StringRef TargetTriple,
              llvm::StringRef DataLayout);

  ModuleCache(const ModuleCache &) = delete;
  ModuleCache &operator=(const ModuleCache &) = delete;

  bool enabled() const { return !Options.CacheDir.empty(); }

  /// The configuration string recorded in interfaces and hashed into keys.
  const std::string &configuration() const;

  llvm::SmallString<256> path(llvm::StringRef Canonical,
                              llvm::StringRef ModulePath,
                              llvm::StringRef Suffix,
                              uint64_t SourceHash) const;

  /// Reads a cached interface when a compatible entry and, unless the caller
  /// only needs the interface, its object file exist.
  std::optional<CachedInterface> loadInterface(llvm::StringRef Canonical,
                                               llvm::StringRef ModulePath,
                                               uint64_t CacheHash,
                                               bool InterfaceOnly) const;

  /// Writes the interface to the cache. I/O failures leave the compilation
  /// result intact.
  void writeInterface(const semir::Module &Module, llvm::StringRef ModulePath,
                      llvm::StringRef Canonical, uint64_t CacheHash) const;

private:
  std::string keyDigest(llvm::StringRef ModulePath) const;
  static uint64_t sourceHash(llvm::StringRef Path);

  const Options &Options;
  std::string TargetTriple;
  std::string DataLayout;
  mutable std::string CacheConfiguration;
  mutable std::string CacheKeyDigest;
  mutable std::string CacheKeyModulePath;
  mutable bool CacheConfigurationReady = false;
  mutable bool CacheKeyDigestReady = false;
};

/// Compiles the module graph rooted at one source file and owns every unit.
class ModuleCompiler {
public:
  ModuleCompiler(const Options &Options, SourceManager &SourceManager,
                 DiagnosticEngine &Diagnostics,
                 const TargetConfiguration &Target, std::string DataLayout,
                 std::string OutputPath, bool LinkMode);

  ModuleCompiler(const ModuleCompiler &) = delete;
  ModuleCompiler &operator=(const ModuleCompiler &) = delete;

  ModuleUnit *compile(llvm::StringRef Path, llvm::StringRef ModulePath,
                      bool AllowCache, bool InterfaceOnly = false);
  llvm::ArrayRef<std::unique_ptr<ModuleUnit>> getUnits() const { return Units; }
  bool checkDuplicateExternalSymbols();

private:
  llvm::SmallVector<ImportSpec, 0> collectImports(
      ParsedFile &Parsed, bool WarnPlacement,
      llvm::SmallVectorImpl<SourceLocation> *PlacementWarnings = nullptr) const;

  const Options &Options;
  SourceManager &SourceManager;
  DiagnosticEngine &Diagnostics;
  const TargetConfiguration &Target;
  std::string DataLayout;
  std::string OutputPath;
  bool LinkMode = false;
  ModuleResolver Resolver;
  ModuleCache Cache;
  llvm::LLVMContext Context;
  llvm::StringMap<ModuleUnit *> ByPath;
  llvm::SmallVector<std::unique_ptr<ModuleUnit>, 0> Units;
  llvm::StringMap<std::string> ModuleSources;
  llvm::StringMap<std::string> SourceModules;
};

codegen::TargetSettings makeTargetSettings(const Options &Options);

bool wantsOptimizationRemarks(const Options &Options);
llvm::Expected<llvm::remarks::Format> parseRemarkFormat(const Options &Options);
std::string defaultRecordPath(llvm::StringRef Output,
                              llvm::remarks::Format Format);
std::string defaultOutputPath(llvm::StringRef Input, const Options &Options);

void applyOutputKind(codegen::EmissionSettings &Settings,
                     const Options &Options, codegen::OutputKind Kind);
codegen::EmissionSettings makeEmissionSettings(const Options &Options);
codegen::LinkSettings makeLinkSettings(const Options &Options);

/// Resolves a package-qualified module name to its prebuilt interface.
std::string resolveInterfaceModule(llvm::StringRef Module,
                                   llvm::ArrayRef<std::string> Packages);

/// Writes the requested module, object, assembly, or bitcode output. Returns
/// the process exit code.
int writeProgramOutput(const Options &Options, llvm::Module &Module,
                       llvm::StringRef Output);

/// Writes the C header requested by the options. Returns the process exit
/// code.
int writeProgramHeader(const Options &Options, const ModuleUnit &MainUnit,
                       llvm::StringRef ModulePath, llvm::StringRef Output);

/// Writes the interface requested by --emit-interface. Returns the process
/// exit code.
int writeProgramInterface(const Options &Options, const ModuleUnit &MainUnit,
                          llvm::StringRef ModulePath,
                          llvm::StringRef InterfaceDataLayout);

/// Emits one object per module and links the executable. Returns the process
/// exit code.
int linkProgram(const Options &Options,
                llvm::ArrayRef<std::unique_ptr<ModuleUnit>> Units,
                llvm::StringRef Output);

} // namespace pllvm::driver

#endif // PLLVM_LIB_DRIVER_DRIVERINTERNAL_H
