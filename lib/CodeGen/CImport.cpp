// SPDX-License-Identifier: Apache-2.0
#include "CImportCache.h"
#include "CImportInternal.h"

#include "pllvm/Support/Version.h"

#include "clang/Basic/SourceManager.h"
#include "clang/Basic/Version.h"
#include "clang/Frontend/ASTUnit.h"

#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <memory>
#include <string>
#include <utility>

using namespace llvm;

namespace pllvm::codegen {

namespace {

struct NullCImportHooks : CImportHooks {
  bool hasFunction(StringRef) const override { return false; }
  void addFunction(StringRef, semir::FunctionId) override {}
  bool hasGlobal(StringRef) const override { return false; }
  void addGlobal(StringRef, semir::GlobalId) override {}
  bool hasConstant(StringRef) const override { return false; }
  void addConstant(StringRef, semir::TypeId, semir::ConstantId) override {}
  void addNamedType(StringRef, semir::TypeId) override {}
  void applyFunctionDefaults(semir::Function &) override {}
  bool exportsDeclarations() const override { return false; }
};

} // namespace

CImporter::Impl::Impl(semir::Module &Module, CImportOptions CImportOpts,
                      CImportHooks &Hooks, DiagnosticEngine &Diagnostics)
    : Module(Module), Options(std::move(CImportOpts)), Hooks(Hooks),
      Diagnostics(Diagnostics) {
  std::string Triple = Options.TargetTriple;
  if (Triple.empty())
    Triple = sys::getDefaultTargetTriple();
  TargetTriple = llvm::Triple(Triple);
  PointerWidth = TargetTriple.isArch64Bit() ? 64 : 32;
}

CImporter::CImporter(semir::Module &Module, CImportOptions Options,
                     CImportHooks &Hooks, DiagnosticEngine &Diagnostics)
    : Implementation(std::make_unique<Impl>(Module, std::move(Options), Hooks,
                                            Diagnostics)) {}

CImporter::~CImporter() = default;

bool CImporter::isSkippedMacro(StringRef QualifiedName) const {
  return Implementation->SkippedMacros.contains(QualifiedName);
}

void CImporter::importHeader(StringRef Header, StringRef NameSpace) {
  std::string Owned = Header.str();
  Implementation->importCHeaders(Owned, NameSpace);
}

void CImporter::importHeaders(ArrayRef<std::string> Headers,
                              StringRef NameSpace) {
  Implementation->importCHeaders(Headers, NameSpace);
}

bool CImporter::isCAbiAggregate(semir::TypeId Type) const {
  return Implementation->isCAbiAggregate(Type);
}

bool CImporter::classifyCAbiSignature(semir::TypeId ReturnType,
                                      ArrayRef<semir::TypeId> Params,
                                      CAbiInfo &ReturnAbi,
                                      SmallVectorImpl<CAbiInfo> &ParameterAbi) {
  return Implementation->classifyCAbiSignature(ReturnType, Params, ReturnAbi,
                                               ParameterAbi);
}

void CImporter::createCExportWrapper(semir::FunctionId SourceFunction,
                                     ArrayRef<CAbiInfo> ParameterAbi,
                                     CAbiInfo ReturnAbi) {
  Implementation->createCExportWrapper(SourceFunction, ParameterAbi, ReturnAbi);
}

void CImporter::addCAbiAttributes(semir::Function &Function,
                                  const CAbiInfo &ReturnAbi,
                                  ArrayRef<CAbiInfo> ParameterAbi) {
  Implementation->addABIAttributes(Function, ReturnAbi, ParameterAbi);
}

void CImporter::addTargetExtensionAttributes(semir::Function &Function) {
  Implementation->addTargetExtensionAttributes(Function);
}

bool CImporter::queryLayouts(StringRef Source, CImportLayouts &Layouts) {
  return Implementation->collectLayouts(Source, Layouts);
}

uint64_t CImporter::headerSetFingerprint(const CImportOptions &Options,
                                         ArrayRef<std::string> Headers) {
  if (Headers.empty())
    return 0;
  CImportCache Cache(Options, Headers, /*Persistent=*/false);
  const CImportHeaderSet &Set = Cache.prepare();
  if (Set.ParsePath.empty())
    return 0;

  semir::Module Module;
  NullCImportHooks Hooks;
  SourceManager SourceManagerRef;
  DiagnosticEngine Diagnostics(SourceManagerRef);
  Impl Compiler(Module, Options, Hooks, Diagnostics);
  std::unique_ptr<ParsedUnit> Unit =
      Compiler.parseTranslationUnit(Set.ParsePath, "", true);
  if (!Unit)
    return 0;
  uint64_t Hash = 0;
  auto Mix = [&](StringRef Value) { Hash = hash_combine(Hash, Value); };
  clang::SourceManager &SourceManager = Unit->Unit->getSourceManager();
  StringRef MainFile;
  if (auto Main =
          SourceManager.getFileEntryRefForID(SourceManager.getMainFileID()))
    MainFile = Main->getName();
  for (const auto &Dependency :
       CImportCache::collectDependencies(*Unit->Unit)) {
    // The umbrella that names the header set is a transient file with a
    // random name. The headers it includes are hashed through their own
    // entries, so hashing the umbrella would make the fingerprint unstable.
    if (Dependency.first == MainFile)
      continue;
    Mix(Dependency.first);
    Mix(utohexstr(Dependency.second));
  }
  Mix(pllvm::version());
  Mix(clang::getClangFullVersion());
  Mix(Options.TargetTriple);
  for (const std::string &Path : Options.IncludePaths)
    Mix(Path);
  for (const std::string &Path : Options.SystemIncludePaths)
    Mix(Path);
  for (const std::string &Define : Options.Defines)
    Mix(Define);
  Mix(Options.Standard);
  return Hash;
}

} // namespace pllvm::codegen
