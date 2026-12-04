// SPDX-License-Identifier: Apache-2.0
#include "pllvm/CodeGen/CImport.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/raw_ostream.h"

#include <cstddef>
#include <cstdint>

using namespace pllvm;

namespace {

struct Hooks : codegen::CImportHooks {
  bool hasFunction(llvm::StringRef) const override { return false; }
  void addFunction(llvm::StringRef, semir::FunctionId) override {}
  bool hasGlobal(llvm::StringRef) const override { return false; }
  void addGlobal(llvm::StringRef, semir::GlobalId) override {}
  bool hasConstant(llvm::StringRef) const override { return false; }
  void addConstant(llvm::StringRef, semir::TypeId, semir::ConstantId) override {
  }
  void addNamedType(llvm::StringRef, semir::TypeId) override {}
  void applyFunctionDefaults(semir::Function &) override {}
  bool exportsDeclarations() const override { return false; }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size) {
  llvm::SmallString<128> Path;
  if (llvm::sys::fs::createTemporaryFile("pllvm-cimport-fuzz", "h", Path))
    return 0;
  {
    std::error_code Error;
    llvm::raw_fd_ostream Stream(Path, Error, llvm::sys::fs::OF_None);
    if (Error)
      return 0;
    Stream.write(reinterpret_cast<const char *>(Data), Size);
  }
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  semir::Module Module;
  Hooks Hooks;
  codegen::CImportOptions Options;
  Options.TargetTriple = "x86_64-unknown-linux-gnu";
  codegen::CImporter Importer(Module, Options, Hooks, Diagnostics);
  Importer.importHeader(Path, "fuzz");
  llvm::sys::fs::remove(Path);
  return 0;
}
