// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_CODEGEN_CIMPORT_H
#define PLLVM_CODEGEN_CIMPORT_H

#include "pllvm/SemIR/SemIR.h"
#include "pllvm/Support/Diagnostics.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"

#include <memory>
#include <string>

namespace pllvm::codegen {

/// Configuration for parsing C headers into SemIR.
struct CImportOptions {
  std::string TargetTriple;
  std::string SourceDirectory;
  llvm::SmallVector<std::string, 0> IncludePaths;
  llvm::SmallVector<std::string, 0> SystemIncludePaths;
  llvm::SmallVector<std::string, 0> Defines;
  std::string Standard;
  std::string DeploymentTarget;
  std::string CacheDir;
  bool Verbose = false;
};

/// Callbacks used to register imported declarations in the language-level
/// module tables. CodeGen owns C parsing and ABI classification; Sema owns the
/// names visible to pllvm source.
class CImportHooks {
public:
  virtual ~CImportHooks() = default;

  virtual bool hasFunction(llvm::StringRef Name) const = 0;
  virtual void addFunction(llvm::StringRef Name, semir::FunctionId Id) = 0;
  virtual bool hasGlobal(llvm::StringRef Name) const = 0;
  virtual void addGlobal(llvm::StringRef Name, semir::GlobalId Id) = 0;
  virtual bool hasConstant(llvm::StringRef Name) const = 0;
  virtual void addConstant(llvm::StringRef Name, semir::TypeId Type,
                           semir::ConstantId Value) = 0;
  virtual void addNamedType(llvm::StringRef Name, semir::TypeId Type) = 0;
  virtual void applyFunctionDefaults(semir::Function &Function) = 0;
  /// Whether the current importC statement re-exports its declarations.
  virtual bool exportsDeclarations() const = 0;
};

struct CAbiPart {
  semir::TypeId Type;
  uint64_t Offset = 0;
};

struct CAbiInfo {
  semir::TypeId LogicalType;
  semir::TypeId AbiReturn;
  bool Aggregate = false;
  bool Supported = true;
  bool SRet = false;
  bool ByVal = false;
  bool Indirect = false;
  bool Ignored = false;
  bool InReg = false;
  bool SignExt = false;
  bool ZeroExt = false;
  bool AlignStack = false;
  uint64_t Size = 0;
  uint64_t Align = 0;
  uint64_t StorageSize = 0;
  llvm::SmallVector<CAbiPart, 0> ParamParts;
  llvm::SmallVector<CAbiPart, 0> ReturnParts;
};

struct CImportLayoutField {
  std::string Name;
  uint64_t OffsetBits = 0;
  int BitWidth = -1;
};

struct CImportLayoutRecord {
  std::string Name;
  bool Union = false;
  uint64_t Size = 0;
  uint64_t Align = 0;
  llvm::SmallVector<CImportLayoutField, 0> Fields;
};

struct CImportLayoutEnumMember {
  std::string Name;
  int64_t Value = 0;
};

struct CImportLayoutEnum {
  std::string Name;
  uint64_t Size = 0;
  uint64_t Align = 0;
  llvm::SmallVector<CImportLayoutEnumMember, 0> Members;
};

struct CImportLayoutTypedef {
  std::string Name;
  uint64_t Size = 0;
  uint64_t Align = 0;
};

struct CImportLayouts {
  llvm::SmallVector<CImportLayoutRecord, 0> Records;
  llvm::SmallVector<CImportLayoutEnum, 0> Enums;
  llvm::SmallVector<CImportLayoutTypedef, 0> Typedefs;
};

/// Parses C headers through clang, converts declarations into SemIR, and
/// classifies C aggregate ABIs for the configured target.
class CImporter {
public:
  CImporter(semir::Module &Module, CImportOptions Options, CImportHooks &Hooks,
            DiagnosticEngine &Diagnostics);
  ~CImporter();

  CImporter(const CImporter &) = delete;
  CImporter &operator=(const CImporter &) = delete;

  /// Imports one header under nameSpace. Reports diagnostics on failure.
  void importHeader(llvm::StringRef Header, llvm::StringRef NameSpace);

  /// Imports a header set as one translation unit under nameSpace. Later
  /// headers see declarations from earlier ones, and the cache is keyed by the
  /// whole set.
  void importHeaders(llvm::ArrayRef<std::string> Headers,
                     llvm::StringRef NameSpace);

  /// Computes a fingerprint of a header set and its transitive includes under
  /// the import options. Returns zero when the headers cannot be parsed.
  static uint64_t headerSetFingerprint(const CImportOptions &Options,
                                       llvm::ArrayRef<std::string> Headers);

  /// Returns whether a function-like or unevaluable C macro was skipped.
  bool isSkippedMacro(llvm::StringRef QualifiedName) const;

  /// Returns whether type uses the aggregate C ABI.
  bool isCAbiAggregate(semir::TypeId Type) const;

  /// Classifies an exported function signature for aggregate ABI lowering.
  bool classifyCAbiSignature(semir::TypeId ReturnType,
                             llvm::ArrayRef<semir::TypeId> Params,
                             CAbiInfo &ReturnAbi,
                             llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi);

  /// Emits the internal aggregate wrapper used by a #[c_export] function.
  void createCExportWrapper(semir::FunctionId SourceFunction,
                            llvm::ArrayRef<CAbiInfo> ParameterAbi,
                            CAbiInfo ReturnAbi);

  /// Adds the ABI attributes selected by clang to an exported signature.
  void addCAbiAttributes(semir::Function &Function, const CAbiInfo &ReturnAbi,
                         llvm::ArrayRef<CAbiInfo> ParameterAbi);

  /// Adds the extension attributes clang selects for a non-external function.
  void addTargetExtensionAttributes(semir::Function &Function);

  /// Parses a synthetic C declaration source and returns record, enum, and
  /// typedef layouts for validating C export signatures.
  bool queryLayouts(llvm::StringRef Source, CImportLayouts &Layouts);

private:
  struct Impl;
  std::unique_ptr<Impl> Implementation;
};

} // namespace pllvm::codegen

#endif // PLLVM_CODEGEN_CIMPORT_H
