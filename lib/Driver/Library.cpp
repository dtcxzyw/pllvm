// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Library.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"

#include <memory>
#include <string>

using namespace llvm;

namespace pllvm::library {

namespace {

struct LoadedSource {
  std::string Contents;
  std::string DisplayPath;
};

std::string SourceDirectory;
StringMap<std::unique_ptr<LoadedSource>> LoadedSources;

} // namespace

static StringRef relativeModulePath(StringRef ModulePath) {
  if (ModulePath == "pllvm")
    return {};
  return ModulePath.drop_front(StringRef("pllvm.").size());
}

static void addFileCandidates(StringRef ModulePath,
                              SmallVectorImpl<SmallString<256>> &Files) {
  StringRef Relative = relativeModulePath(ModulePath);
  if (Relative.empty()) {
    Files.emplace_back("lib.pll");
    Files.emplace_back("root.pll");
    return;
  }
  SmallString<128> Path(Relative);
  for (char &C : Path)
    if (C == '.')
      C = '/';
  SmallString<256> Candidate(Path);
  Candidate += ".pll";
  Files.push_back(std::move(Candidate));
  Candidate = Path;
  sys::path::append(Candidate, "lib.pll");
  Files.push_back(std::move(Candidate));
  Candidate = Path;
  sys::path::append(Candidate, "root.pll");
  Files.push_back(std::move(Candidate));
}

static bool readSourceFile(StringRef ModulePath, StringRef &Source,
                           std::string &DisplayPath) {
  auto It = LoadedSources.find(ModulePath);
  if (It != LoadedSources.end()) {
    Source = It->second->Contents;
    DisplayPath = It->second->DisplayPath;
    return true;
  }

  SmallVector<SmallString<256>, 3> Candidates;
  addFileCandidates(ModulePath, Candidates);
  for (const SmallString<256> &Name : Candidates) {
    SmallString<256> File(SourceDirectory);
    sys::path::append(File, Name);
    auto Buffer = MemoryBuffer::getFile(File);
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

bool isLibraryModule(StringRef ModulePath) {
  if (ModulePath == "pllvm")
    return true;
  if (!ModulePath.starts_with("pllvm."))
    return false;
  // Compiler intrinsics live in `pllvm.meta` and have no source module.
  if (ModulePath == "pllvm.meta" || ModulePath.starts_with("pllvm.meta."))
    return false;
  return true;
}

void setLibraryDirectory(StringRef Directory) {
  SourceDirectory = Directory.str();
  LoadedSources.clear();
}

bool lookupLibrarySource(StringRef ModulePath, StringRef &Source,
                         std::string &DisplayPath) {
  if (SourceDirectory.empty() || !isLibraryModule(ModulePath))
    return false;
  return readSourceFile(ModulePath, Source, DisplayPath);
}

} // namespace pllvm::library
