// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/LibcPackage.h"

#include "LibcPackageSources.inc"

#include "llvm/ADT/ArrayRef.h"

namespace pllvm::libc {

namespace {

/// One bundled libc area. The generated arrays end with a NUL terminator that
/// is not part of the source text.
struct AreaSource {
  llvm::StringRef Name;
  llvm::ArrayRef<unsigned char> Source;
};

const AreaSource Areas[] = {
    {"ctype", llvm::ArrayRef<unsigned char>(LibcCtypeSourceData,
                                            sizeof(LibcCtypeSourceData) - 1)},
    {"limits", llvm::ArrayRef<unsigned char>(LibcLimitsSourceData,
                                             sizeof(LibcLimitsSourceData) - 1)},
    {"string", llvm::ArrayRef<unsigned char>(LibcStringSourceData,
                                             sizeof(LibcStringSourceData) - 1)},
    {"stdlib", llvm::ArrayRef<unsigned char>(LibcStdlibSourceData,
                                             sizeof(LibcStdlibSourceData) - 1)},
    {"stdio", llvm::ArrayRef<unsigned char>(LibcStdioSourceData,
                                            sizeof(LibcStdioSourceData) - 1)},
    {"math", llvm::ArrayRef<unsigned char>(LibcMathSourceData,
                                           sizeof(LibcMathSourceData) - 1)},
    {"time", llvm::ArrayRef<unsigned char>(LibcTimeSourceData,
                                           sizeof(LibcTimeSourceData) - 1)},
    {"errno", llvm::ArrayRef<unsigned char>(LibcErrnoSourceData,
                                            sizeof(LibcErrnoSourceData) - 1)},
    {"posix", llvm::ArrayRef<unsigned char>(LibcPosixSourceData,
                                            sizeof(LibcPosixSourceData) - 1)},
};

} // namespace

bool isLibcPackage(llvm::StringRef ModulePath) {
  return ModulePath.starts_with("pllvm.libc.");
}

llvm::StringRef getLibcPackageSource(llvm::StringRef ModulePath) {
  llvm::StringRef Area = ModulePath.rsplit('.').second;
  for (const AreaSource &Source : Areas)
    if (Source.Name == Area)
      return llvm::StringRef(
          reinterpret_cast<const char *>(Source.Source.data()),
          Source.Source.size());
  return {};
}

} // namespace pllvm::libc
