// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/LibcPackage.h"

#include "LibcPackageSources.inc"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"

#include <memory>
#include <string>

namespace pllvm::libc {

namespace {

/// One bundled libc area. The generated arrays end with a NUL terminator that
/// is not part of the source text.
struct AreaSource {
  llvm::StringRef Name;
  llvm::ArrayRef<unsigned char> Source;
};

} // namespace

static const AreaSource Areas[] = {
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

static std::string SourceDirectory;
static llvm::StringMap<std::unique_ptr<std::string>> LoadedSources;

static llvm::StringRef getEmbeddedSource(llvm::StringRef Area) {
  for (const AreaSource &Source : Areas)
    if (Source.Name == Area)
      return llvm::StringRef(
          reinterpret_cast<const char *>(Source.Source.data()),
          Source.Source.size());
  return {};
}

void setSourceDirectory(llvm::StringRef Directory) {
  SourceDirectory = Directory.str();
  LoadedSources.clear();
}

bool isLibcPackage(llvm::StringRef ModulePath) {
  return ModulePath.starts_with("pllvm.libc.");
}

llvm::StringRef getLibcPackageSource(llvm::StringRef ModulePath) {
  llvm::StringRef Area = ModulePath.rsplit('.').second;
  std::string AreaName = Area.str();
  if (!SourceDirectory.empty()) {
    auto It = LoadedSources.find(AreaName);
    if (It != LoadedSources.end())
      return *It->second;
    llvm::SmallString<256> File(SourceDirectory);
    llvm::sys::path::append(File, AreaName + ".pll");
    auto Buffer = llvm::MemoryBuffer::getFile(File);
    if (Buffer) {
      auto &Slot = LoadedSources[AreaName];
      Slot = std::make_unique<std::string>((*Buffer)->getBuffer().str());
      return *Slot;
    }
  }
  return getEmbeddedSource(Area);
}

} // namespace pllvm::libc
