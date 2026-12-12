// SPDX-License-Identifier: Apache-2.0
#include "CImportCache.h"

#include "CImportInternal.h"

#include "pllvm/CodeGen/CodeGen.h"
#include "pllvm/Support/Color.h"
#include "pllvm/Support/Version.h"

#include "clang/AST/ASTContext.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticIDs.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/FileManager.h"
#include "clang/Basic/Version.h"
#include "clang/Frontend/ASTUnit.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Lex/HeaderSearchOptions.h"
#include "clang/Serialization/PCHContainerOperations.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"

#include <algorithm>
#include <string>
#include <utility>

using namespace llvm;

namespace pllvm::codegen {

static uint64_t hashHeaderContents(StringRef Contents) {
  return static_cast<uint64_t>(hash_value(Contents));
}

void collectHeaderDirectories(const CImportOptions &Options,
                              SmallVectorImpl<StringRef> &Directories) {
  Directories.push_back(Options.SourceDirectory);
  for (const std::string &Path : Options.IncludePaths)
    Directories.push_back(Path);
  for (const std::string &Path : Options.SystemIncludePaths)
    Directories.push_back(Path);
  Directories.push_back("/usr/local/include");
  Directories.push_back("/usr/include/x86_64-linux-gnu");
  Directories.push_back("/usr/include");
}

SmallString<256> resolveHeaderPath(ArrayRef<StringRef> Directories,
                                   StringRef Header) {
  SmallString<256> HeaderPath(Header);
  if (sys::path::is_absolute(HeaderPath))
    return HeaderPath;
  for (StringRef Directory : Directories) {
    if (Directory.empty())
      continue;
    SmallString<256> Candidate(Directory);
    sys::path::append(Candidate, Header);
    if (sys::fs::exists(Candidate))
      return Candidate;
  }
  return HeaderPath;
}

CImportCache::CImportCache(const CImportOptions &Options,
                           ArrayRef<std::string> Headers, bool Persistent)
    : Options(Options), Headers(Headers.begin(), Headers.end()),
      Persistent(Persistent) {}

CImportCache::~CImportCache() {
  if (RemoveUmbrella)
    sys::fs::remove(Set.UmbrellaPath);
}

std::string CImportCache::buildUmbrellaSource() const {
  size_t UmbrellaSize = 0;
  for (const SmallString<256> &Path : Set.Resolved)
    UmbrellaSize += Path.size() + 12;
  std::string Source;
  Source.reserve(UmbrellaSize);
  for (const SmallString<256> &Path : Set.Resolved) {
    Source += "#include \"";
    SmallString<256> Slashed(Path);
    sys::path::native(Slashed, sys::path::Style::posix);
    Source += Slashed.str().str();
    Source += "\"\n";
  }
  return Source;
}

uint64_t CImportCache::computeCacheKey() const {
  SmallVector<std::string, 8> ArgumentStorage;
  ArgumentStorage.push_back("-x");
  ArgumentStorage.push_back("c-header");
  std::string TargetTriple = Options.TargetTriple;
  if (TargetTriple.empty())
    TargetTriple = sys::getDefaultTargetTriple();
  if (!Options.DeploymentTarget.empty())
    TargetTriple = withDeploymentTarget(TargetTriple, Options.DeploymentTarget);
  ArgumentStorage.push_back("-target");
  ArgumentStorage.push_back(TargetTriple);
  for (const std::string &Path : Options.IncludePaths)
    ArgumentStorage.push_back("-I" + Path);
  for (const std::string &Path : Options.SystemIncludePaths)
    ArgumentStorage.push_back("-isystem" + Path);
  ArgumentStorage.push_back("-isystem/usr/local/include");
  ArgumentStorage.push_back("-isystem/usr/include/x86_64-linux-gnu");
  ArgumentStorage.push_back("-isystem/usr/include");
  for (const std::string &Define : Options.Defines)
    ArgumentStorage.push_back("-D" + Define);
  if (!Options.Standard.empty())
    ArgumentStorage.push_back("-std=" + Options.Standard);

  uint64_t Key = 0;
  auto Mix = [&](StringRef Value) { Key = hash_combine(Key, Value); };
  Mix("pllvm.importC.v3");
  Mix(pllvm::version());
  Mix(clang::getClangFullVersion());
  Key = hash_combine(Key, Set.Resolved.size());
  for (const SmallString<256> &Path : Set.Resolved) {
    Mix(Path);
    if (auto HeaderBuffer = MemoryBuffer::getFile(Path))
      Mix((*HeaderBuffer)->getBuffer());
  }
  for (const std::string &Argument : ArgumentStorage)
    Mix(Argument);
  return Key;
}

const CImportHeaderSet &CImportCache::prepare() {
  SmallVector<StringRef, 16> Directories;
  collectHeaderDirectories(Options, Directories);
  Set.Resolved.reserve(Headers.size());
  for (const std::string &Header : Headers)
    Set.Resolved.push_back(resolveHeaderPath(Directories, Header));
  Set.ParsePath = Set.Resolved.front();

  std::string UmbrellaSource;
  if (!Persistent || Set.Resolved.size() > 1)
    UmbrellaSource = buildUmbrellaSource();

  if (Persistent) {
    if (!Options.CacheDir.empty()) {
      CacheKey = computeCacheKey();
      Set.CachePath = Options.CacheDir;
      sys::path::append(Set.CachePath, "importC");
      sys::fs::create_directories(Set.CachePath);
      sys::path::append(Set.CachePath, utohexstr(CacheKey) + ".pch");
      if (!UmbrellaSource.empty()) {
        Set.UmbrellaPath = Set.CachePath;
        sys::path::replace_extension(Set.UmbrellaPath, ".h");
        // Clang's PCH reader rejects an input file whose modification time
        // changed, so keep the generated umbrella byte- and timestamp-stable
        // across runs. Rewriting it on every run made the cache depend on how
        // long the previous compilation took.
        auto ExistingUmbrella = MemoryBuffer::getFile(Set.UmbrellaPath);
        if (!ExistingUmbrella ||
            (*ExistingUmbrella)->getBuffer() != UmbrellaSource) {
          std::error_code Ec;
          raw_fd_ostream Stream(Set.UmbrellaPath, Ec, sys::fs::OF_None);
          if (!Ec)
            Stream << UmbrellaSource;
          Set.UmbrellaRewritten = true;
        }
        Set.ParsePath = Set.UmbrellaPath;
      }
    } else if (!UmbrellaSource.empty()) {
      int Fd = -1;
      if (!sys::fs::createTemporaryFile("pllvm-importc", "h", Fd,
                                        Set.UmbrellaPath)) {
        raw_fd_ostream Stream(Fd, true);
        Stream << UmbrellaSource;
        RemoveUmbrella = true;
        Set.ParsePath = Set.UmbrellaPath;
      }
    }
    Set.DependencyPath = Set.CachePath;
    Set.DependencyPath += ".deps";
  } else {
    int Fd = -1;
    if (!sys::fs::createTemporaryFile("pllvm-importc-fp", "h", Fd,
                                      Set.UmbrellaPath)) {
      raw_fd_ostream Stream(Fd, true);
      Stream << UmbrellaSource;
      RemoveUmbrella = true;
      Set.ParsePath = Set.UmbrellaPath;
    } else {
      Set.ParsePath.clear();
    }
  }
  return Set;
}

SmallVector<std::pair<std::string, uint64_t>, 16>
CImportCache::collectDependencies(clang::ASTUnit &Unit) {
  SmallVector<std::pair<std::string, uint64_t>, 16> Dependencies;
  clang::SourceManager &SourceManager = Unit.getSourceManager();
  for (auto It = SourceManager.fileinfo_begin();
       It != SourceManager.fileinfo_end(); ++It) {
    StringRef Path = It->first.getName();
    // Prefer the buffer clang already loaded; reading every transitive include
    // again after parsing is otherwise a second pass over the header set.
    if (std::optional<StringRef> Contents =
            It->second->getBufferDataIfLoaded()) {
      Dependencies.push_back({Path.str(), hashHeaderContents(*Contents)});
      continue;
    }
    auto Buffer = MemoryBuffer::getFile(Path);
    if (!Buffer)
      continue;
    Dependencies.push_back(
        {Path.str(), hashHeaderContents((*Buffer)->getBuffer())});
  }
  sort(Dependencies,
       [](const auto &A, const auto &B) { return A.first < B.first; });
  Dependencies.erase(
      unique(Dependencies,
             [](const auto &A, const auto &B) { return A.first == B.first; }),
      Dependencies.end());
  return Dependencies;
}

bool CImportCache::dependenciesMatch(StringRef DependencyPath) {
  auto Buffer = MemoryBuffer::getFile(DependencyPath);
  if (!Buffer)
    return false;
  SmallVector<StringRef, 32> Lines;
  (*Buffer)->getBuffer().split(Lines, '\n');
  if (Lines.empty() || Lines.front() != "pllvm.importC.deps.v1")
    return false;
  for (StringRef Line : ArrayRef(Lines).drop_front()) {
    Line = Line.rtrim();
    if (Line.empty())
      continue;
    auto Separator = Line.find('\t');
    if (Separator == StringRef::npos)
      return false;
    uint64_t Expected = 0;
    if (Line.take_front(Separator).getAsInteger(16, Expected))
      return false;
    auto File = MemoryBuffer::getFile(Line.drop_front(Separator + 1));
    if (!File || hashHeaderContents((*File)->getBuffer()) != Expected)
      return false;
  }
  return true;
}

bool CImportCache::writeDependencyFile(clang::ASTUnit &Unit,
                                       StringRef DependencyPath) {
  std::error_code Error;
  raw_fd_ostream Stream(DependencyPath, Error);
  if (Error)
    return false;
  Stream << "pllvm.importC.deps.v1\n";
  for (const auto &Dependency : collectDependencies(Unit))
    Stream << utohexstr(Dependency.second) << '\t' << Dependency.first << '\n';
  return true;
}

bool CImporter::Impl::saveCachedUnit(ParsedUnit &Parsed, StringRef CachePath) {
  return !Parsed.Unit->Save(CachePath);
}

bool CImporter::Impl::loadCachedUnit(ParsedUnit &Parsed, StringRef CachePath,
                                     clang::CompilerInvocation &Invocation) {
  Parsed.PCHContainerOps = std::make_shared<clang::PCHContainerOperations>();
  auto *Reader = Parsed.PCHContainerOps->getReaderOrNull("raw");
  if (!Reader)
    return false;
  auto DiagOpts = std::make_shared<clang::DiagnosticOptions>();
  Parsed.Diagnostics = new clang::DiagnosticsEngine(
      new clang::DiagnosticIDs(), *DiagOpts,
      new ImportDiagnosticConsumer(Diagnostics, "C header: ",
                                   /*ReportErrors=*/false),
      true);
  Parsed.Invocation = std::make_shared<clang::CompilerInvocation>(Invocation);
  Parsed.Unit = clang::ASTUnit::LoadFromASTFile(
      CachePath, *Reader, clang::ASTUnit::LoadEverything,
      vfs::getRealFileSystem(), DiagOpts, Parsed.Diagnostics,
      clang::FileSystemOptions(), Invocation.getHeaderSearchOpts(),
      &Invocation.getLangOpts(), /*OnlyLocalDecls=*/false,
      clang::CaptureDiagsKind::None);
  if (!Parsed.Unit)
    return false;
  initializeCodeGen(Parsed);
  return true;
}

void CImporter::Impl::importCHeaders(ArrayRef<std::string> Headers,
                                     StringRef NameSpace) {
  if (Headers.empty())
    return;
  // Every importC statement parses its own translation unit. Drop the state
  // that is only meaningful while converting one unit so a later statement
  // cannot resolve macros or reuse clang declaration addresses from an earlier
  // one.
  CRecordNamespace.clear();
  RecordTypes.clear();
  EnumTypes.clear();
  FilledRecords.clear();
  CMacroIntegers.clear();

  CImportCache Cache(Options, Headers);
  const CImportHeaderSet &Set = Cache.prepare();
  std::string HeaderText = join(Headers, ", ");

  bool CacheHit = false;
  std::unique_ptr<ParsedUnit> ParsedUnit;
  if (!Set.UmbrellaRewritten && !Set.CachePath.empty() &&
      sys::fs::exists(Set.CachePath) && sys::fs::exists(Set.DependencyPath) &&
      CImportCache::dependenciesMatch(Set.DependencyPath)) {
    ParsedUnit = std::make_unique<struct ParsedUnit>();
    auto Invocation = makeInvocation(Set.ParsePath, true);
    if (loadCachedUnit(*ParsedUnit, Set.CachePath, *Invocation)) {
      CacheHit = true;
      if (Options.Verbose)
        reportVerbose() << "importC cache hit for '" << HeaderText << "'\n";
    } else {
      ParsedUnit.reset();
    }
  }
  if (!ParsedUnit) {
    ParsedUnit = parseTranslationUnit(Set.ParsePath, "C header: ", true);
    if (Options.Verbose && !Set.CachePath.empty())
      reportVerbose() << "importC cache miss for '" << HeaderText << "'\n";
  }
  if (!ParsedUnit) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot parse C header '" + HeaderText + "'"});
    return;
  }

  Parsed = ParsedUnit.get();
  AST = &ParsedUnit->Unit->getASTContext();
  importCDeclarations(NameSpace);
  CRecordNamespace.clear();
  Parsed = nullptr;
  AST = nullptr;

  if (!CacheHit && !Set.CachePath.empty())
    saveCachedUnit(*ParsedUnit, Set.CachePath);
  if (!CacheHit && !Set.CachePath.empty())
    CImportCache::writeDependencyFile(*ParsedUnit->Unit, Set.DependencyPath);
}

} // namespace pllvm::codegen
