// SPDX-License-Identifier: Apache-2.0
#include "DriverInternal.h"

#include "pllvm/Support/Version.h"

#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <string>

namespace pllvm::driver {

ModuleCache::ModuleCache(const pllvm::Options &Options,
                         llvm::StringRef TargetTriple,
                         llvm::StringRef DataLayout)
    : Options(Options), TargetTriple(TargetTriple), DataLayout(DataLayout) {}

const std::string &ModuleCache::configuration() const {
  if (CacheConfigurationReady)
    return CacheConfiguration;
  std::string &Configuration = CacheConfiguration;
  for (const std::string &Cfg : Options.CFG) {
    if (!Configuration.empty())
      Configuration += ",";
    Configuration += Cfg;
  }
  if (Options.PgoGenerate)
    Configuration += ";pgo=generate";
  if (!Options.PgoUse.empty())
    Configuration += ";pgo-use=" + llvm::utohexstr(sourceHash(Options.PgoUse));
  if (!Options.PgoSample.empty())
    Configuration +=
        ";pgo-sample=" + llvm::utohexstr(sourceHash(Options.PgoSample));
  if (Options.PgoContextSensitive)
    Configuration += ";pgo-cs";
  Configuration += ";target-cpu=" + Options.TargetCPU;
  Configuration += ";target-features=" + Options.TargetFeatures;
  Configuration += ";tune-cpu=" + Options.TuneCPU;
  if (Options.DebugInfo)
    Configuration += ";debug";
  if (Options.DebugLineTablesOnly)
    Configuration += ";line-tables";
  if (Options.DebugPubnames)
    Configuration += ";pubnames";
  if (Options.DebugCodeView || debugUsesCodeView(Options))
    Configuration += ";codeview";
  if (Options.SplitDwarf)
    Configuration += ";split-dwarf";
  if (!Options.SplitDwarfKind.empty())
    Configuration += ";split-debuginfo=" + Options.SplitDwarfKind;
  if (!Options.DebugCompression.empty())
    Configuration += ";debug-compression=" + Options.DebugCompression;
  if (!Options.DwarfVersion.empty())
    Configuration += ";dwarf-version=" + Options.DwarfVersion;
  if (Options.DefaultNounwind)
    Configuration += ";default-nounwind";
  if (Options.DefaultNoundef)
    Configuration += ";default-noundef";
  if (!Options.DefaultFastMath.empty())
    Configuration += ";default-fast-math=" + Options.DefaultFastMath;
  if (!Options.OptLevel.empty())
    Configuration += ";opt=" + Options.OptLevel;
  if (!Options.CodegenUnits.empty())
    Configuration += ";codegen-units=" + Options.CodegenUnits;
  if (Options.Freestanding)
    Configuration += ";freestanding";
  for (const std::string &Sanitizer : Options.Sanitizers)
    Configuration += ";sanitize=" + Sanitizer;
  if (!Options.PathRemaps.empty()) {
    uint64_t RemapHash = llvm::hash_combine_range(Options.PathRemaps);
    Configuration += ";path-remaps=" + llvm::utohexstr(RemapHash);
  }
  if (!Options.DebugCompilationDir.empty())
    Configuration +=
        ";debug-compilation-dir=" +
        llvm::utohexstr(llvm::hash_value(Options.DebugCompilationDir));
  CacheConfigurationReady = true;
  return Configuration;
}

std::string ModuleCache::keyDigest(llvm::StringRef ModulePath) const {
  if (CacheKeyDigestReady && CacheKeyModulePath == ModulePath)
    return CacheKeyDigest;
  uint64_t ConfigurationHash = llvm::hash_value(
      (configuration() + "|" + ModulePath.str() + "|" + TargetTriple + "|" +
       DataLayout + "|" + std::string(pllvm::version())));
  CacheKeyDigest = llvm::utohexstr(ConfigurationHash);
  CacheKeyModulePath = ModulePath.str();
  CacheKeyDigestReady = true;
  return CacheKeyDigest;
}

llvm::SmallString<256> ModuleCache::path(llvm::StringRef Canonical,
                                         llvm::StringRef ModulePath,
                                         llvm::StringRef Suffix,
                                         uint64_t SourceHash) const {
  llvm::SmallString<256> Result(Options.CacheDir);
  if (Result.empty())
    return Result;
  llvm::SmallString<256> Encoded(Canonical);
  for (char &C : Encoded) {
    if (C == '/' || C == '\\')
      C = '_';
  }
  llvm::sys::path::append(Result, Encoded);
  Result += "." + llvm::Twine(SourceHash).str();
  Result += ".";
  Result += keyDigest(ModulePath);
  Result += Suffix;
  return Result;
}

uint64_t ModuleCache::sourceHash(llvm::StringRef Path) {
  auto BufferOrErr = llvm::MemoryBuffer::getFile(Path);
  if (!BufferOrErr)
    return 0;
  return llvm::hash_value((*BufferOrErr)->getBuffer());
}

std::optional<ModuleCache::CachedInterface>
ModuleCache::loadInterface(llvm::StringRef Canonical,
                           llvm::StringRef ModulePath, uint64_t CacheHash,
                           bool InterfaceOnly) const {
  if (!enabled())
    return std::nullopt;
  llvm::SmallString<256> InterfacePath =
      path(Canonical, ModulePath, ".plli", CacheHash);
  llvm::SmallString<256> ObjectPath =
      path(Canonical, ModulePath, ".o", CacheHash);
  if (!llvm::sys::fs::exists(InterfacePath) ||
      (!InterfaceOnly && !llvm::sys::fs::exists(ObjectPath)))
    return std::nullopt;
  auto BufferOrErr = llvm::MemoryBuffer::getFile(InterfacePath);
  if (!BufferOrErr)
    return std::nullopt;
  llvm::StringRef Text = (*BufferOrErr)->getBuffer();
  if (!semir::interfaceIsCompatible(Text, ModulePath, TargetTriple, DataLayout,
                                    configuration()))
    return std::nullopt;
  auto InterfaceOrErr = semir::readInterface(Text);
  if (!InterfaceOrErr) {
    llvm::consumeError(InterfaceOrErr.takeError());
    return std::nullopt;
  }
  CachedInterface Cached;
  Cached.Module = std::move(*InterfaceOrErr);
  if (!InterfaceOnly)
    Cached.ObjectPath = ObjectPath.str().str();
  return Cached;
}

void ModuleCache::writeInterface(const semir::Module &Module,
                                 llvm::StringRef ModulePath,
                                 llvm::StringRef Canonical,
                                 uint64_t CacheHash) const {
  if (!enabled())
    return;
  llvm::sys::fs::create_directories(Options.CacheDir);
  llvm::SmallString<256> InterfacePath =
      path(Canonical, ModulePath, ".plli", CacheHash);
  std::error_code Ec;
  llvm::raw_fd_ostream InterfaceStream(InterfacePath, Ec,
                                       llvm::sys::fs::OF_None);
  if (!Ec)
    semir::writeInterface(Module, ModulePath, TargetTriple, DataLayout,
                          configuration(), InterfaceStream);
}

} // namespace pllvm::driver
