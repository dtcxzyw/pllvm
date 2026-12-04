// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_CODEGEN_CIMPORTINTERNAL_H
#define PLLVM_LIB_CODEGEN_CIMPORTINTERNAL_H

#include "pllvm/CodeGen/CImport.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Type.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/CodeGen/CGFunctionInfo.h"
#include "clang/CodeGen/ModuleBuilder.h"
#include "clang/Frontend/ASTUnit.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Serialization/PCHContainerOperations.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/TargetParser/Triple.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace pllvm::codegen {

/// Appends the name importC registers for a declaration: the namespace, a '.',
/// and the declaration name. Type declarations keep the separator even for an
/// empty namespace; value declarations drop it.
void setQualifiedName(llvm::SmallVectorImpl<char> &Out,
                      llvm::StringRef NameSpace, llvm::StringRef Name,
                      bool AlwaysSeparate);

/// Directories searched for a header named by importC, in lookup order.
void collectHeaderDirectories(
    const CImportOptions &Options,
    llvm::SmallVectorImpl<llvm::StringRef> &Directories);

llvm::SmallString<256>
resolveHeaderPath(llvm::ArrayRef<llvm::StringRef> Directories,
                  llvm::StringRef Header);

/// Forwards clang diagnostics into the pllvm diagnostic engine. C import is
/// best-effort: declarations that cannot be represented are reported by the
/// importer and skipped, not treated as fatal compiler errors.
class ImportDiagnosticConsumer : public clang::DiagnosticConsumer {
public:
  ImportDiagnosticConsumer(DiagnosticEngine &Diagnostics,
                           llvm::StringRef Prefix, bool ReportErrors = true);

  void HandleDiagnostic(clang::DiagnosticsEngine::Level Level,
                        const clang::Diagnostic &Info) override;

private:
  DiagnosticEngine &Diagnostics;
  std::string Prefix;
  bool ReportErrors;
};

/// A clang translation unit and the code-generation state attached to it.
struct ParsedUnit {
  std::unique_ptr<clang::ASTUnit> Unit;
  std::unique_ptr<llvm::LLVMContext> Context;
  std::unique_ptr<clang::CodeGenerator> CodeGen;
  clang::CodeGen::CodeGenModule *CGM = nullptr;
  llvm::IntrusiveRefCntPtr<clang::DiagnosticsEngine> Diagnostics;
  std::shared_ptr<clang::PCHContainerOperations> PCHContainerOps;
  std::shared_ptr<clang::CompilerInvocation> Invocation;

  ~ParsedUnit() = default;
};

struct CImporter::Impl {
  Impl(semir::Module &Module, CImportOptions CImportOpts, CImportHooks &Hooks,
       DiagnosticEngine &Diagnostics);

  semir::Module &Module;
  CImportOptions Options;
  CImportHooks &Hooks;
  DiagnosticEngine &Diagnostics;
  unsigned PointerWidth = 64;
  llvm::Triple TargetTriple;
  clang::ASTContext *AST = nullptr;
  ParsedUnit *Parsed = nullptr;
  /// Data layout of the target used by every parsed unit in this importer.
  std::optional<llvm::DataLayout> TargetDataLayout;

  llvm::StringSet<> SkippedMacros;
  llvm::StringMap<int64_t> CMacroIntegers;
  std::string CRecordNamespace;
  /// Set when convertCType had to substitute a placeholder for a C type it
  /// cannot represent. Callers skip the declaration instead of exporting the
  /// placeholder.
  bool UnsupportedCType = false;

  llvm::DenseMap<const clang::RecordDecl *, llvm::StringMap<semir::TypeId>>
      RecordTypes;
  llvm::DenseMap<const clang::EnumDecl *, llvm::StringMap<semir::TypeId>>
      EnumTypes;
  llvm::DenseSet<const clang::RecordDecl *> FilledRecords;

  /// Cached results of scalar signature classification. Each entry keeps the
  /// full key so a hash collision can never return another signature's ABI.
  struct ScalarSignature {
    semir::TypeId ReturnType;
    llvm::SmallVector<semir::TypeId, 4> Params;
    CAbiInfo ReturnAbi;
    llvm::SmallVector<CAbiInfo, 4> ParameterAbi;
  };
  llvm::DenseMap<uint64_t, llvm::SmallVector<ScalarSignature, 1>>
      ScalarSignatures;

  uint64_t getTypeSize(semir::TypeId Type) const;
  const llvm::DataLayout &dataLayout();

  // Type conversion and record layout.
  semir::TypeId convertCType(clang::QualType Type);
  semir::TypeId convertLLVMType(llvm::Type *Type);
  struct CRecordLayout {
    llvm::SmallVector<semir::TypeId, 0> Fields;
    llvm::SmallVector<semir::NameId, 0> FieldNames;
    bool Packed = false;
  };
  CRecordLayout buildCRecordLayout(clang::RecordDecl *Decl);
  void makeStorageFields(uint64_t Size, uint64_t Align,
                         llvm::SmallVectorImpl<semir::TypeId> &Fields);
  semir::TypeId getRecordType(clang::RecordDecl *Decl);
  semir::TypeId getEnumType(clang::EnumDecl *Decl);
  void fillRecordType(clang::RecordDecl *Decl, semir::TypeId Type);

  // ABI classification and wrappers.
  bool isCAbiAggregate(semir::TypeId Type) const;
  bool classifyCAbiSignature(semir::TypeId ReturnType,
                             llvm::ArrayRef<semir::TypeId> Params,
                             CAbiInfo &ReturnAbi,
                             llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi);
  bool classifyFunctionAbi(clang::FunctionDecl *Function,
                           semir::TypeId LogicalReturn,
                           llvm::ArrayRef<semir::TypeId> LogicalParams,
                           CAbiInfo &ReturnAbi,
                           llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi);
  bool classifyValue(const clang::CodeGen::ABIArgInfo &Info, bool IsReturn,
                     clang::QualType CType, semir::TypeId Logical,
                     CAbiInfo &Result);
  bool fillCoercedParts(llvm::Type *Coerced, semir::TypeId Logical,
                        CAbiInfo &Result, bool IsReturn);
  bool sameShape(semir::TypeId A, semir::TypeId B) const;
  /// Structural type equality used to recognize the same C symbol imported
  /// under more than one namespace. Named types compare by shape because each
  /// translation unit creates its own named types.
  bool structurallyEqual(semir::TypeId A, semir::TypeId B) const;
  bool isHFA(semir::TypeId Type, unsigned &Members) const;
  bool isHFAImpl(semir::TypeId Type, unsigned &Members,
                 std::optional<semir::FloatKind> &Base) const;
  void warnFallback(llvm::StringRef Name, llvm::StringRef Reason);

  void addABIAttributes(semir::Function &Function, const CAbiInfo &ReturnAbi,
                        llvm::ArrayRef<CAbiInfo> ParameterAbi);
  void addTargetExtensionAttributes(semir::Function &Function);
  std::pair<bool, bool> targetExtension(semir::TypeId Type, bool IsReturn);

  llvm::DenseMap<uint64_t, std::pair<bool, bool>> ExtensionCache;

  semir::FunctionId
  createCAbiWrapper(semir::FunctionId RealFunction, semir::TypeId RealType,
                    llvm::ArrayRef<semir::TypeId> LogicalParams,
                    llvm::ArrayRef<CAbiInfo> ParameterAbi, CAbiInfo ReturnAbi,
                    llvm::StringRef SourceName);

  // Clang translation-unit setup and parsing.
  std::unique_ptr<ParsedUnit>
  parseTranslationUnit(llvm::StringRef Path, llvm::StringRef DiagnosticPrefix,
                       bool DetailedRecord, bool ForExport);
  std::unique_ptr<ParsedUnit>
  parseExportSource(llvm::StringRef Source,
                    llvm::StringRef DiagnosticPrefix = "C ABI classifier: ");
  bool collectLayouts(llvm::StringRef Source, CImportLayouts &Layouts);
  void initializeCodeGen(ParsedUnit &Parsed);
  std::shared_ptr<clang::CompilerInvocation>
  makeInvocation(llvm::StringRef Path, bool DetailedRecord);

  // Header, dependency, and PCH caching.
  bool loadCachedUnit(ParsedUnit &Parsed, llvm::StringRef CachePath,
                      clang::CompilerInvocation &Invocation);
  bool saveCachedUnit(ParsedUnit &Parsed, llvm::StringRef CachePath);
  void importCHeaders(llvm::ArrayRef<std::string> Headers,
                      llvm::StringRef NameSpace);

  // Declaration and macro importing.
  void importCRecord(clang::RecordDecl *Decl, llvm::StringRef NameSpace);
  void importCEnum(clang::EnumDecl *Decl, llvm::StringRef NameSpace);
  void importCTypedef(clang::TypedefNameDecl *Decl, llvm::StringRef NameSpace);
  void importCVar(clang::VarDecl *Decl, llvm::StringRef NameSpace);
  void importCMacro(clang::MacroInfo *Info, llvm::StringRef Name,
                    llvm::StringRef NameSpace);
  void importCDeclarations(llvm::StringRef NameSpace,
                           llvm::StringRef HeaderPath);
  void importCFunction(clang::FunctionDecl *Decl, llvm::StringRef NameSpace);

  /// C symbols already imported, keyed by their unqualified C name. These
  /// survive across importC statements so the same C symbol imported under two
  /// namespaces resolves to one declaration.
  struct ImportedCFunction {
    /// Function exposed to pllvm source (a wrapper for aggregate ABIs, or the
    /// declaration itself when the logical signature is used directly).
    semir::FunctionId Exposed;
    /// The declaration carrying the C ABI and the unqualified C symbol name.
    semir::FunctionId Real;
    semir::TypeId ReturnType;
    llvm::SmallVector<semir::TypeId, 4> Params;
    bool VarArg = false;
  };
  llvm::StringMap<ImportedCFunction> ImportedCFunctions;
  llvm::StringMap<semir::GlobalId> ImportedCGlobals;

  // C ABI source generation and export wrappers.
  void createCExportWrapper(semir::FunctionId SourceId,
                            llvm::ArrayRef<CAbiInfo> ParameterAbi,
                            CAbiInfo ReturnAbi);
  bool buildCAbiSource(semir::TypeId ReturnType,
                       llvm::ArrayRef<semir::TypeId> Params,
                       std::string &Source, std::string &Error);
};

} // namespace pllvm::codegen

#endif // PLLVM_LIB_CODEGEN_CIMPORTINTERNAL_H
