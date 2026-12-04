// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Library.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"

#include <cstddef>
#include <memory>
#include <string>

namespace pllvm::library {

namespace {

struct EmbeddedLibrarySource {
  const char *ModulePath;
  const char *SourcePath;
  const unsigned char *Data;
  size_t Size;
};

#include "LibrarySources.inc"

struct LoadedSource {
  std::string Contents;
  std::string DisplayPath;
};

std::string SourceDirectory;
llvm::StringMap<std::unique_ptr<LoadedSource>> LoadedSources;

} // namespace

static const EmbeddedLibrarySource *
findEmbeddedSource(llvm::StringRef ModulePath) {
  for (const EmbeddedLibrarySource &Source : EmbeddedLibrarySources)
    if (ModulePath == Source.ModulePath)
      return &Source;
  return nullptr;
}

static llvm::StringRef relativeModulePath(llvm::StringRef ModulePath) {
  if (ModulePath == "pllvm")
    return {};
  return ModulePath.drop_front(llvm::StringRef("pllvm.").size());
}

static void
addFileCandidates(llvm::StringRef ModulePath,
                  llvm::SmallVectorImpl<llvm::SmallString<256>> &Files) {
  llvm::StringRef Relative = relativeModulePath(ModulePath);
  if (Relative.empty()) {
    Files.emplace_back("lib.pll");
    Files.emplace_back("root.pll");
    return;
  }
  llvm::SmallString<128> Path(Relative);
  for (char &C : Path)
    if (C == '.')
      C = '/';
  llvm::SmallString<256> Candidate(Path);
  Candidate += ".pll";
  Files.push_back(std::move(Candidate));
  Candidate = Path;
  llvm::sys::path::append(Candidate, "lib.pll");
  Files.push_back(std::move(Candidate));
  Candidate = Path;
  llvm::sys::path::append(Candidate, "root.pll");
  Files.push_back(std::move(Candidate));
}

static bool readSourceFile(llvm::StringRef ModulePath, llvm::StringRef &Source,
                           std::string &DisplayPath) {
  auto It = LoadedSources.find(ModulePath);
  if (It != LoadedSources.end()) {
    Source = It->second->Contents;
    DisplayPath = It->second->DisplayPath;
    return true;
  }

  llvm::SmallVector<llvm::SmallString<256>, 3> Candidates;
  addFileCandidates(ModulePath, Candidates);
  for (const llvm::SmallString<256> &Name : Candidates) {
    llvm::SmallString<256> File(SourceDirectory);
    llvm::sys::path::append(File, Name);
    auto Buffer = llvm::MemoryBuffer::getFile(File);
    if (!Buffer)
      continue;
    auto Loaded = std::make_unique<LoadedSource>();
    Loaded->Contents = (*Buffer)->getBuffer().str();
    Loaded->DisplayPath = File.str().str();
    LoadedSources[ModulePath] = std::move(Loaded);
    LoadedSource &Slot = *LoadedSources[ModulePath];
    Source = Slot.Contents;
    DisplayPath = Slot.DisplayPath;
    return true;
  }
  return false;
}

bool isLibraryModule(llvm::StringRef ModulePath) {
  if (ModulePath == "pllvm")
    return true;
  if (!ModulePath.starts_with("pllvm."))
    return false;
  // Compiler intrinsics live in `pllvm.meta` and have no source module.
  if (ModulePath == "pllvm.meta" || ModulePath.starts_with("pllvm.meta."))
    return false;
  return true;
}

void setLibraryDirectory(llvm::StringRef Directory) {
  SourceDirectory = Directory.str();
  LoadedSources.clear();
}

bool lookupLibrarySource(llvm::StringRef ModulePath, llvm::StringRef &Source,
                         std::string &DisplayPath) {
  if (!isLibraryModule(ModulePath))
    return false;
  if (!SourceDirectory.empty() &&
      readSourceFile(ModulePath, Source, DisplayPath))
    return true;

  const EmbeddedLibrarySource *Embedded = findEmbeddedSource(ModulePath);
  if (!Embedded)
    return false;
  Source = llvm::StringRef(reinterpret_cast<const char *>(Embedded->Data),
                           Embedded->Size);
  DisplayPath = (llvm::Twine("library/") + Embedded->SourcePath).str();
  return true;
}

} // namespace pllvm::library
