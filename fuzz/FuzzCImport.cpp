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
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  llvm::SmallString<128> path;
  if (llvm::sys::fs::createTemporaryFile("pllvm-cimport-fuzz", "h", path))
    return 0;
  {
    std::error_code error;
    llvm::raw_fd_ostream stream(path, error, llvm::sys::fs::OF_None);
    if (error)
      return 0;
    stream.write(reinterpret_cast<const char *>(data), size);
  }
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  semir::Module module;
  Hooks hooks;
  codegen::CImportOptions options;
  options.TargetTriple = "x86_64-unknown-linux-gnu";
  codegen::CImporter importer(module, options, hooks, diagnostics);
  importer.importHeader(path, "fuzz");
  llvm::sys::fs::remove(path);
  return 0;
}
