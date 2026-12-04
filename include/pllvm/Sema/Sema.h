// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SEMA_SEMA_H
#define PLLVM_SEMA_SEMA_H

#include "pllvm/Parse/Parser.h"
#include "pllvm/SemIR/SemIR.h"
#include "pllvm/Sema/MetaDefinitions.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <memory>
#include <string>

namespace pllvm {

struct ImportedModule {
  const semir::Module *Module = nullptr;
  const MetaExports *Meta = nullptr;
  SourceLocation Location;
  SourceRange Range;
  std::string Path;
  std::string Alias;
  llvm::SmallVector<std::pair<std::string, std::string>, 0> Selected;
  llvm::SmallVector<SourceRange, 0> SelectedRanges;
  llvm::SmallVector<std::string, 0> ExposedNames;
  bool Glob = false;
  /// The module came from a prebuilt interface, whose declarations are
  /// already filtered to the exported set.
  bool FromInterface = false;
};

struct SemaOptions {
  std::string TargetTriple;
  std::string DataLayout;
  std::string TargetCPU;
  std::string TargetFeatures;
  std::string TuneCPU;
  std::string OptLevel;
  std::string ModulePath;
  std::string SourceDirectory;
  std::string SourceFilename;
  llvm::SmallVector<std::string, 0> CIncludePaths;
  llvm::SmallVector<std::string, 0> CSystemIncludePaths;
  llvm::SmallVector<std::string, 0> CDefines;
  std::string CStandard;
  std::string CCacheDir;
  bool Verbose = false;
  llvm::SmallVector<ImportedModule, 0> ImportedModules;
  llvm::SmallVector<std::string, 0> Config;
  bool DefaultNounwind = false;
  bool DefaultNoundef = false;
  unsigned TemplateInstantiationDepth = 256;
};

/// Checks a parsed file and produces SemIR.
class Sema {
public:
  Sema(SourceManager &SourceManager, ParsedFile &Parsed,
       DiagnosticEngine &Diagnostics, SemaOptions Options);
  ~Sema();

  Sema(const Sema &) = delete;
  Sema &operator=(const Sema &) = delete;

  llvm::Expected<semir::Module> run();
  std::unique_ptr<MetaExports> takeMetaExports();

private:
  struct Impl;
  std::unique_ptr<Impl> P;
};

} // namespace pllvm

#endif // PLLVM_SEMA_SEMA_H
