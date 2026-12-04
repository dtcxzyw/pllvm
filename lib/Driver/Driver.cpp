// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Driver.h"

#include "pllvm/CodeGen/CImport.h"
#include "pllvm/CodeGen/CodeGen.h"
#include "pllvm/CodeGen/ExportHeader.h"
#include "pllvm/Driver/LibcPackage.h"
#include "pllvm/IR/IR.h"
#include "pllvm/Parse/Conditional.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Macros.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/SemIR/Interface.h"
#include "pllvm/SemIR/SemIRDump.h"
#include "pllvm/Sema/Sema.h"
#include "pllvm/Support/Config.h"
#include "pllvm/Support/Demangle.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "pllvm/Support/Version.h"
#include "pllvm/Syntax/ParseTreeDump.h"

#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Basic/TargetOptions.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Remarks/RemarkFormat.h"
#include "llvm/Remarks/RemarkLinker.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/IPO/SampleProfile.h"
#include "llvm/Transforms/Instrumentation/InstrProfiling.h"
#include "llvm/Transforms/Instrumentation/PGOInstrumentation.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pllvm::driver {

static uint64_t hashContents(llvm::StringRef Contents) {
  uint64_t Hash = 1469598103934665603ull;
  for (char C : Contents) {
    Hash ^= static_cast<unsigned char>(C);
    Hash *= 1099511628211ull;
  }
  return Hash;
}

static std::string defaultOutputPath(llvm::StringRef Input,
                                     const Options &Opts) {
  if (!Opts.Output.empty())
    return Opts.Output;
  llvm::SmallString<128> Path(Input);
  llvm::sys::path::replace_extension(Path, "");
  if (Opts.EmitLLVM)
    return (Path + ".bc").str();
  if (Opts.EmitLLVMText)
    return (Path + ".ll").str();
  if (Opts.EmitAsm)
    return (Path + ".s").str();
  if (Opts.EmitObj || Opts.Compile)
    return (Path + ".o").str();
  return "a.out";
}

/// One importC statement's header set. Each statement is parsed as its own
/// translation unit, so the cache fingerprint must be computed per set rather
/// than over every header imported by the module.
using CHeaderSet = llvm::SmallVector<std::string, 2>;

static void
collectImportCHeaders(const ParsedFile &Parsed,
                      llvm::SmallVectorImpl<CHeaderSet> &HeaderSets) {
  for (NodeId Item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(Item) != NodeKind::MetaImportC)
      continue;
    TokenIndex Start = Parsed.Tree.getTokenIndex(Item);
    TokenIndex End = Parsed.Tree.getEndTokenIndex(Item);
    CHeaderSet Headers;
    for (TokenIndex Index = Start;
         Index.getRawEncoding() <= End.getRawEncoding();
         Index = TokenIndex(Index.getRawEncoding() + 1)) {
      const Token &CurrentToken = Parsed.Tokens.getToken(Index);
      if (CurrentToken.Kind == TokenKind::Identifier &&
          Parsed.Tokens.getSpelling(Index) == "as")
        break;
      if (CurrentToken.Kind != TokenKind::String)
        continue;
      llvm::StringRef Spelling = Parsed.Tokens.getSpelling(Index);
      if (Spelling.size() >= 2 && Spelling.front() == '"' &&
          Spelling.back() == '"')
        Spelling = Spelling.slice(1, Spelling.size() - 1);
      Headers.push_back(Spelling.str());
    }
    if (!Headers.empty())
      HeaderSets.push_back(std::move(Headers));
  }
}

static codegen::TargetSettings makeTargetSettings(const Options &Opts) {
  codegen::TargetSettings Settings;
  Settings.Triple = Opts.Target;
  Settings.CPU = Opts.TargetCPU;
  Settings.Features = Opts.TargetFeatures;
  Settings.TuneCPU = Opts.TuneCPU;
  Settings.DebugCompression = Opts.DebugCompression;
  return Settings;
}

static bool wantsOptimizationRemarks(const Options &Opts) {
  return Opts.SaveOptimizationRecord || !Opts.RpassRemarks.empty() ||
         !Opts.RpassMissedRemarks.empty() ||
         !Opts.RpassAnalysisRemarks.empty() || !Opts.RemarkGroups.empty();
}

static llvm::Expected<llvm::remarks::Format>
parseRemarkFormat(const Options &Opts) {
  if (!Opts.OptimizationRecordFormatSet ||
      Opts.OptimizationRecordFormat.empty())
    return llvm::remarks::Format::YAML;
  return llvm::remarks::parseFormat(Opts.OptimizationRecordFormat);
}

static std::string defaultRecordPath(llvm::StringRef Output,
                                     llvm::remarks::Format Format) {
  llvm::SmallString<256> Path(Output);
  llvm::sys::path::replace_extension(Path, "");
  Path += Format == llvm::remarks::Format::Bitstream ? ".opt.bitstream"
                                                     : ".opt.yaml";
  return Path.str().str();
}

static void applyOutputKind(codegen::EmissionSettings &Settings,
                            const Options &Opts, codegen::OutputKind Kind) {
  Settings.Kind = Kind;
  Settings.SplitDwarf = Opts.SplitDwarf && Kind == codegen::OutputKind::Object;
  if (Opts.SplitDwarfKind == "packed")
    Settings.SplitDwarf = false;
}

static codegen::EmissionSettings makeEmissionSettings(const Options &Opts) {
  codegen::EmissionSettings Settings;
  Settings.Target = makeTargetSettings(Opts);
  codegen::OutputKind Kind = codegen::OutputKind::Object;
  if (Opts.EmitLLVM)
    Kind = codegen::OutputKind::Bitcode;
  else if (Opts.EmitLLVMText)
    Kind = codegen::OutputKind::LLVMText;
  else if (Opts.EmitAsm)
    Kind = codegen::OutputKind::Assembly;
  applyOutputKind(Settings, Opts, Kind);
  Settings.OptLevel = codegen::parseOptimizationLevel(Opts.OptLevel);
  Settings.UseClangDriver = true;
  Settings.Verbose = Opts.Verbose;
  Settings.StripDebugInfo =
      !Opts.Strip.empty() && Opts.Strip != "false" && Opts.Strip != "none";
  Settings.DebugInfo = Opts.DebugInfo;
  Settings.PgoGenerate = Opts.PgoGenerate;
  Settings.PgoContextSensitive = Opts.PgoContextSensitive;
  Settings.PgoUse = Opts.PgoUse;
  Settings.PgoSample = Opts.PgoSample;
  Settings.DwarfVersion = Opts.DwarfVersion;
  Settings.DebugLineTablesOnly = Opts.DebugLineTablesOnly;
  Settings.DebugCodeView = Opts.DebugCodeView;
  Settings.Sanitizers.assign(Opts.Sanitizers.begin(), Opts.Sanitizers.end());
  Settings.RpassRemarks.assign(Opts.RpassRemarks.begin(),
                               Opts.RpassRemarks.end());
  Settings.RpassMissedRemarks.assign(Opts.RpassMissedRemarks.begin(),
                                     Opts.RpassMissedRemarks.end());
  Settings.RpassAnalysisRemarks.assign(Opts.RpassAnalysisRemarks.begin(),
                                       Opts.RpassAnalysisRemarks.end());
  Settings.RemarkGroups.assign(Opts.RemarkGroups.begin(),
                               Opts.RemarkGroups.end());
  Settings.SaveOptimizationRecord = Opts.SaveOptimizationRecord;
  Settings.DiagnosticsShowHotness = Opts.DiagnosticsShowHotness;
  Settings.OptimizationRecordFormatSet = Opts.OptimizationRecordFormatSet;
  Settings.OptimizationRecordFormat = Opts.OptimizationRecordFormat;
  Settings.OptimizationRecordFile = Opts.OptimizationRecordFile;
  Settings.OptimizationRecordPasses = Opts.OptimizationRecordPasses;
  return Settings;
}

static std::string expandTargetFeatures(llvm::StringRef TripleName,
                                        llvm::StringRef Cpu,
                                        llvm::StringRef Features) {
  llvm::SmallVector<llvm::StringRef, 8> Parts;
  Features.split(Parts, ',');
  std::vector<std::string> ExplicitFeatures;
  std::vector<std::string> FeatureVector;
  for (llvm::StringRef Part : Parts) {
    Part = Part.trim();
    if (Part.empty())
      continue;
    std::string Text = Part.str();
    ExplicitFeatures.push_back(Text);
    FeatureVector.push_back(Text);
  }
  clang::DiagnosticOptions DiagnosticOptions;
  clang::DiagnosticsEngine Diagnostics(new clang::DiagnosticIDs(),
                                       DiagnosticOptions,
                                       new clang::IgnoringDiagConsumer());
  clang::TargetOptions TargetOptions;
  TargetOptions.Triple = TripleName.str();
  TargetOptions.CPU = Cpu.str();
  TargetOptions.Features = FeatureVector;
  std::unique_ptr<clang::TargetInfo> Target(
      clang::TargetInfo::CreateTargetInfo(Diagnostics, TargetOptions));
  if (!Target)
    return Features.str();
  llvm::StringMap<bool> FeatureMap;
  Target->initFeatureMap(FeatureMap, Diagnostics, Cpu, FeatureVector);
  std::string Expanded;
  for (const auto &Entry : FeatureMap) {
    if (!Entry.second)
      continue;
    if (!Expanded.empty())
      Expanded += ",";
    Expanded += "+";
    Expanded += Entry.first().str();
  }
  for (const std::string &Feature : ExplicitFeatures) {
    llvm::SmallVector<llvm::StringRef, 32> ExpandedParts;
    llvm::StringRef(Expanded).split(ExpandedParts, ',');
    bool Present = false;
    for (llvm::StringRef Candidate : ExpandedParts)
      if (Candidate == Feature) {
        Present = true;
        break;
      }
    if (!Present) {
      if (!Expanded.empty())
        Expanded += ",";
      Expanded += Feature;
    }
  }
  return Expanded;
}

static codegen::LinkSettings makeLinkSettings(const Options &Opts) {
  codegen::LinkSettings Settings;
  Settings.Triple = Opts.Target;
  if (!Opts.LTO.empty() && Opts.LTO != "false" && Opts.LTO != "none")
    Settings.LTO = Opts.LTO;
  if (!Opts.Strip.empty() && Opts.Strip != "false" && Opts.Strip != "none")
    Settings.Strip =
        Opts.Strip == "all" || Opts.Strip == "true" ? "all" : "debug";
  Settings.PgoGenerate = Opts.PgoGenerate;
  Settings.PgoContextSensitive = Opts.PgoContextSensitive;
  Settings.Verbose = Opts.Verbose;
  // LTO runs the optimization pipeline during the link, so that invocation is
  // where remarks and records are produced.
  bool Lto = !Settings.LTO.empty() && Settings.LTO != "false" &&
             Settings.LTO != "none";
  if (Lto) {
    Settings.RpassRemarks = Opts.RpassRemarks;
    Settings.RpassMissedRemarks = Opts.RpassMissedRemarks;
    Settings.RpassAnalysisRemarks = Opts.RpassAnalysisRemarks;
    Settings.RemarkGroups = Opts.RemarkGroups;
    Settings.SaveOptimizationRecord = Opts.SaveOptimizationRecord;
    Settings.DiagnosticsShowHotness = Opts.DiagnosticsShowHotness;
    Settings.OptimizationRecordFormatSet = Opts.OptimizationRecordFormatSet;
    Settings.OptimizationRecordFormat = Opts.OptimizationRecordFormat;
    Settings.OptimizationRecordFile = Opts.OptimizationRecordFile;
    Settings.OptimizationRecordPasses = Opts.OptimizationRecordPasses;
  }
  Settings.ExtraObjects = Opts.LinkObjects;
  Settings.Libraries = Opts.LinkLibraries;
  Settings.SearchPaths = Opts.LinkSearchPaths;
  Settings.LinkArgs = Opts.LinkArgs;
  Settings.Freestanding = Opts.Freestanding;
  return Settings;
}

static bool isModuleSegment(llvm::StringRef Segment) {
  if (Segment.empty())
    return false;
  for (char C : Segment) {
    if (!((C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z') ||
          (C >= '0' && C <= '9') || C == '_' || C == '-'))
      return false;
  }
  return true;
}

static bool validateModulePath(llvm::StringRef Path, std::string &Error) {
  if (Path.empty()) {
    Error = "module path is empty";
    return false;
  }
  size_t Start = 0;
  while (Start <= Path.size()) {
    size_t End = Path.find('.', Start);
    if (End == llvm::StringRef::npos)
      End = Path.size();
    llvm::StringRef Segment = Path.slice(Start, End);
    if (!isModuleSegment(Segment)) {
      Error = Segment.empty() ? "empty path segment"
                              : "invalid path segment '" + Segment.str() + "'";
      return false;
    }
    if (End == Path.size())
      break;
    Start = End + 1;
  }
  return true;
}

static bool isRootFileStem(llvm::StringRef Stem) {
  return Stem == "lib" || Stem == "root" || Stem == "main";
}

namespace {

struct ImportResolution {
  std::string Path;
  std::string ModulePath;
  std::string AmbiguousWith;
};

struct ImportSpec {
  SourceLocation Location;
  SourceRange Range;
  std::string Path;
  std::string Alias;
  /// Filled by the probe phase so a reused parse need not resolve again.
  std::string ResolvedPath;
  std::string ResolvedModulePath;
  std::string AmbiguousWith;
  llvm::SmallVector<std::pair<std::string, std::string>, 0> Selected;
  llvm::SmallVector<SourceRange, 0> SelectedRanges;
  bool Glob = false;
};

struct ModuleUnit {
  std::string Path;
  std::string ModulePath;
  std::unique_ptr<semir::Module> Interface;
  std::unique_ptr<MetaExports> CompileTimeExports;
  std::unique_ptr<llvm::Module> LLVM;
  std::string ObjectPath;
  std::string SplitDwarfName;
  bool InProgress = false;
  bool Compiled = false;
  uint64_t CacheHash = 0;
  std::unique_ptr<ParsedFile> Parsed;
  llvm::SmallVector<std::unique_ptr<TokenizedBuffer>, 0> MetaBuffers;
  /// The unit was loaded from a prebuilt interface rather than source.
  bool FromInterface = false;
};

/// The interface and canonical spelling of a source path, resolved once per
/// invocation so repeated probes of the same module skip the filesystem.
struct ResolvedSource {
  std::string Canonical;
  std::string InterfacePath;
};

class ModuleCompiler {
public:
  ModuleCompiler(const Options &Opts, SourceManager &SourceManager,
                 DiagnosticEngine &Diagnostics, std::string DataLayout,
                 std::string OutputPath, bool LinkMode)
      : OptsRef(Opts), SourceManagerRef(SourceManager),
        Diagnostics(Diagnostics), DataLayout(std::move(DataLayout)),
        OutputPath(std::move(OutputPath)), LinkMode(LinkMode) {
    for (const std::string &Mapping : OptsRef.Packages) {
      size_t Equals = Mapping.find('=');
      if (Equals == std::string::npos)
        continue;
      llvm::StringRef Name = llvm::StringRef(Mapping).take_front(Equals);
      PackageRoot Root;
      Root.Path = llvm::StringRef(Mapping).drop_front(Equals + 1);
      Packages[Name].push_back(std::move(Root));
    }
    for (const std::string &Mapping : OptsRef.ModuleRoots) {
      size_t Equals = Mapping.find('=');
      if (Equals == std::string::npos)
        continue;
      llvm::StringRef Name = llvm::StringRef(Mapping).take_front(Equals);
      PackageRoot Root;
      Root.Path = llvm::StringRef(Mapping).drop_front(Equals + 1);
      ModuleRoots[Name].push_back(std::move(Root));
    }
  }

  ModuleUnit *compile(llvm::StringRef Path, llvm::StringRef ModulePath,
                      bool AllowCache, bool InterfaceOnly = false);
  const std::string &cacheConfiguration() const;
  llvm::SmallString<256> cachePath(llvm::StringRef Canonical,
                                   llvm::StringRef ModulePath,
                                   llvm::StringRef Suffix,
                                   uint64_t SourceHash) const;
  static uint64_t sourceHash(llvm::StringRef Path);
  llvm::ArrayRef<std::unique_ptr<ModuleUnit>> getUnits() const { return Units; }
  bool checkDuplicateExternalSymbols();

private:
  struct PackageRoot {
    llvm::StringRef Path;
    /// realpath of Path, or empty when it cannot be resolved.
    mutable std::string ResolvedPath;
    mutable bool Resolved = false;
  };

  const ResolvedSource &resolveSource(llvm::StringRef Path);
  ImportResolution resolveImport(llvm::StringRef Importer,
                                 llvm::StringRef ModulePath,
                                 llvm::StringRef LocalPath) const;
  std::string modulePathForFile(llvm::StringRef RootName,
                                llvm::StringRef RootPath,
                                llvm::StringRef File) const;
  llvm::SmallVector<ImportSpec, 0> collectImports(
      ParsedFile &Parsed, bool WarnPlacement,
      llvm::SmallVectorImpl<SourceLocation> *PlacementWarnings = nullptr) const;
  bool isMappedPackage(llvm::StringRef Name) const;
  llvm::StringRef packageNameFor(llvm::StringRef ModulePath,
                                 llvm::StringRef Canonical) const;
  const std::string &targetTriple() const;
  const std::string &expandedTargetFeatures() const;
  const Config &moduleConfig() const;
  const std::string &cacheKeyDigest(llvm::StringRef ModulePath) const;
  unsigned dwarfVersion() const;
  uint16_t defaultFastMathFlags() const;

  const Options &OptsRef;
  SourceManager &SourceManagerRef;
  DiagnosticEngine &Diagnostics;
  std::string DataLayout;
  std::string OutputPath;
  bool LinkMode = false;
  llvm::LLVMContext Context;
  llvm::StringMap<ModuleUnit *> ByPath;
  llvm::SmallVector<std::unique_ptr<ModuleUnit>, 0> Units;
  llvm::StringMap<std::string> ModuleSources;
  llvm::StringMap<std::string> SourceModules;
  llvm::StringMap<ResolvedSource> ResolvedSources;
  llvm::StringMap<llvm::SmallVector<PackageRoot, 1>> Packages;
  llvm::StringMap<llvm::SmallVector<PackageRoot, 2>> ModuleRoots;
  mutable std::string CacheConfiguration;
  mutable std::string TargetTripleCache;
  mutable std::string ExpandedFeaturesCache;
  mutable std::string CacheKeyDigest;
  mutable std::string CacheKeyModulePath;
  mutable std::optional<Config> ModuleConfigCache;
  mutable unsigned DwarfVersionCache = 4;
  mutable uint16_t DefaultFastMathFlagsCache = 0;
  mutable bool CacheConfigurationReady = false;
  mutable bool TargetTripleReady = false;
  mutable bool ExpandedFeaturesReady = false;
  mutable bool CacheKeyDigestReady = false;
  mutable bool DwarfVersionReady = false;
  mutable bool DefaultFastMathFlagsReady = false;
};

} // namespace

const ResolvedSource &ModuleCompiler::resolveSource(llvm::StringRef Path) {
  auto [It, Inserted] = ResolvedSources.try_emplace(Path);
  if (!Inserted)
    return It->second;
  ResolvedSource &Resolved = It->second;
  if (llvm::sys::fs::is_directory(Path)) {
    llvm::SmallString<256> Candidate(Path);
    llvm::sys::path::append(Candidate, "lib.plli");
    if (llvm::sys::fs::exists(Candidate)) {
      Resolved.InterfacePath = Candidate.str().str();
    } else {
      Candidate = Path;
      llvm::sys::path::append(Candidate, "root.plli");
      if (llvm::sys::fs::exists(Candidate))
        Resolved.InterfacePath = Candidate.str().str();
    }
  } else if (Path.ends_with(".plli")) {
    Resolved.InterfacePath = Path.str();
  }
  llvm::StringRef Source = Resolved.InterfacePath.empty()
                               ? Path
                               : llvm::StringRef(Resolved.InterfacePath);
  llvm::SmallString<256> Real;
  if (!llvm::sys::fs::real_path(Source, Real))
    Resolved.Canonical = Real.str().str();
  else
    Resolved.Canonical = Source.str();
  return Resolved;
}

llvm::SmallVector<ImportSpec, 0> ModuleCompiler::collectImports(
    ParsedFile &Parsed, bool WarnPlacement,
    llvm::SmallVectorImpl<SourceLocation> *PlacementWarnings) const {
  llvm::SmallVector<ImportSpec, 0> Imports;
  bool SawNonImport = false;
  for (NodeId Item : Parsed.Items) {
    NodeKind ItemKind = Parsed.Tree.getNodeKind(Item);
    if (ItemKind != NodeKind::MetaImport && ItemKind != NodeKind::MetaImportC) {
      SawNonImport = true;
      continue;
    }
    if (SawNonImport) {
      SourceLocation Location = Parsed.Tree.getLocation(Parsed.Tokens, Item);
      if (WarnPlacement)
        Diagnostics.report(DiagnosticID::warn_import_placement, Location);
      else if (PlacementWarnings)
        PlacementWarnings->push_back(Location);
    }
    if (ItemKind != NodeKind::MetaImport)
      continue;
    TokenIndex Start = Parsed.Tree.getTokenIndex(Item);
    TokenIndex End = Parsed.Tree.getEndTokenIndex(Item);
    ImportSpec Spec;
    Spec.Location = Parsed.Tokens.getLocation(Start);
    auto TokenEnd = [&](TokenIndex Index) {
      SourceLocation Location = Parsed.Tokens.getLocation(Index);
      return SourceLocation(Location.getFile(),
                            Location.getOffset() +
                                Parsed.Tokens.getSpelling(Index).size());
    };
    Spec.Range = SourceRange(Spec.Location, TokenEnd(End));
    uint32_t I = Start.getRawEncoding();
    while (I <= End.getRawEncoding() &&
           Parsed.Tokens.getToken(TokenIndex(I)).Kind != TokenKind::Identifier)
      ++I;
    if (I > End.getRawEncoding() ||
        Parsed.Tokens.getSpelling(TokenIndex(I)) == "import")
      ++I;
    if (I <= End.getRawEncoding() &&
        Parsed.Tokens.getToken(TokenIndex(I)).Kind == TokenKind::Identifier)
      Spec.Path = Parsed.Tokens.getSpelling(TokenIndex(I)).str();
    if (Spec.Path.empty())
      continue;
    ++I;
    if (I <= End.getRawEncoding() &&
        Parsed.Tokens.getToken(TokenIndex(I)).Kind == TokenKind::Identifier &&
        Parsed.Tokens.getSpelling(TokenIndex(I)) == "as") {
      ++I;
      if (I <= End.getRawEncoding())
        Spec.Alias = Parsed.Tokens.getSpelling(TokenIndex(I)).str();
      ++I;
    }
    if (I <= End.getRawEncoding() &&
        Parsed.Tokens.getToken(TokenIndex(I)).Kind == TokenKind::DoubleColon) {
      ++I;
      if (I <= End.getRawEncoding() &&
          Parsed.Tokens.getToken(TokenIndex(I)).Kind == TokenKind::Star) {
        Spec.Glob = true;
      } else if (I <= End.getRawEncoding() &&
                 Parsed.Tokens.getToken(TokenIndex(I)).Kind ==
                     TokenKind::LBrace) {
        ++I;
        while (I <= End.getRawEncoding() &&
               Parsed.Tokens.getToken(TokenIndex(I)).Kind !=
                   TokenKind::RBrace) {
          if (Parsed.Tokens.getToken(TokenIndex(I)).Kind ==
              TokenKind::Identifier) {
            TokenIndex NameStart(I);
            std::string Name = Parsed.Tokens.getSpelling(NameStart).str();
            std::string Alias;
            ++I;
            if (I <= End.getRawEncoding() &&
                Parsed.Tokens.getToken(TokenIndex(I)).Kind ==
                    TokenKind::Identifier &&
                Parsed.Tokens.getSpelling(TokenIndex(I)) == "as") {
              ++I;
              if (I <= End.getRawEncoding()) {
                Alias = Parsed.Tokens.getSpelling(TokenIndex(I)).str();
                ++I;
              }
            }
            TokenIndex NameEnd(I - 1);
            SourceRange Range(Parsed.Tokens.getLocation(NameStart),
                              TokenEnd(NameEnd));
            if (I <= End.getRawEncoding() &&
                Parsed.Tokens.getToken(TokenIndex(I)).Kind ==
                    TokenKind::Comma) {
              Range = SourceRange(Parsed.Tokens.getLocation(NameStart),
                                  TokenEnd(TokenIndex(I)));
            } else {
              uint32_t Before = NameStart.getRawEncoding();
              while (Before > 0 &&
                     Parsed.Tokens.getToken(TokenIndex(Before - 1)).Kind !=
                         TokenKind::LBrace) {
                if (Parsed.Tokens.getToken(TokenIndex(Before - 1)).Kind ==
                    TokenKind::Comma) {
                  Range = SourceRange(
                      Parsed.Tokens.getLocation(TokenIndex(Before - 1)),
                      Range.getEnd());
                  break;
                }
                --Before;
              }
            }
            Spec.Selected.emplace_back(Name, Alias);
            Spec.SelectedRanges.push_back(Range);
            continue;
          }
          ++I;
        }
      }
    }
    Imports.push_back(std::move(Spec));
  }
  return Imports;
}

bool ModuleCompiler::isMappedPackage(llvm::StringRef Name) const {
  return Packages.contains(Name);
}

llvm::StringRef
ModuleCompiler::packageNameFor(llvm::StringRef ModulePath,
                               llvm::StringRef Canonical) const {
  if (ModulePath.contains('.'))
    return ModulePath.split('.').first;
  if (!OptsRef.ModulePath.empty() && OptsRef.ModulePath == ModulePath)
    return ModulePath;
  auto Mappings = Packages.find(ModulePath);
  if (Mappings == Packages.end())
    return {};
  for (const PackageRoot &Root : Mappings->second) {
    if (!Root.Resolved) {
      llvm::SmallString<256> Resolved;
      if (!llvm::sys::fs::real_path(Root.Path, Resolved)) {
        Root.ResolvedPath = Resolved.str().str();
        if (!Root.ResolvedPath.empty() && Root.ResolvedPath.back() == '/')
          Root.ResolvedPath.pop_back();
      }
      Root.Resolved = true;
    }
    if (Root.ResolvedPath.empty())
      continue;
    const std::string &RootPath = Root.ResolvedPath;
    if (Canonical == RootPath)
      return ModulePath;
    if (Canonical.starts_with(RootPath) && Canonical.size() > RootPath.size() &&
        (Canonical[RootPath.size()] == '/' ||
         Canonical[RootPath.size()] == '\\'))
      return ModulePath;
  }
  return {};
}

std::string ModuleCompiler::modulePathForFile(llvm::StringRef RootName,
                                              llvm::StringRef RootPath,
                                              llvm::StringRef File) const {
  llvm::StringRef Relative = File;
  if (!Relative.consume_front(RootPath))
    return {};
  Relative = Relative.drop_while([](char C) { return C == '/' || C == '\\'; });
  if (Relative.empty())
    return RootName.str();
  llvm::SmallString<256> Stem(Relative);
  llvm::sys::path::replace_extension(Stem, "");
  std::string Text = Stem.str().str();
  for (char &C : Text)
    if (C == '\\')
      C = '/';
  llvm::SmallVector<llvm::StringRef, 8> Parts;
  llvm::StringRef(Text).split(Parts, '/');
  if (Parts.size() == 1 &&
      (Parts[0] == "lib" || Parts[0] == "root" || Parts[0] == RootName))
    return RootName.str();
  std::string Result = RootName.str();
  for (llvm::StringRef Part : Parts) {
    if (Part.empty() || Part == "." || Part == "..")
      return {};
    Result += ".";
    Result += Part;
  }
  return Result;
}

ImportResolution
ModuleCompiler::resolveImport(llvm::StringRef Importer,
                              llvm::StringRef ModulePath,
                              llvm::StringRef LocalPath) const {
  auto TryCandidate = [](llvm::StringRef Candidate) -> std::string {
    if (llvm::sys::fs::exists(Candidate))
      return Candidate.str();
    return {};
  };

  llvm::SmallString<256> ImporterDir(Importer);
  llvm::sys::path::remove_filename(ImporterDir);
  llvm::StringRef Last = LocalPath.rsplit('.').second;
  if (Last.empty())
    Last = LocalPath;
  llvm::SmallString<128> Relative(LocalPath);
  for (char &C : Relative)
    if (C == '.')
      C = '/';
  bool ModuleHasDot = ModulePath.contains('.');
  bool LocalHasDot = LocalPath.contains('.');

  auto Finish = [&](llvm::StringRef Path) {
    ImportResolution Result;
    Result.Path = Path.str();
    Result.ModulePath = ModulePath.str();
    return Result;
  };
  auto FinishRoot = [&](llvm::StringRef Path, llvm::StringRef RootName,
                        llvm::StringRef RootPath) {
    ImportResolution Result;
    Result.Path = Path.str();
    Result.ModulePath = modulePathForFile(RootName, RootPath, Path);
    if (Result.ModulePath.empty())
      Result.ModulePath = ModulePath.str();
    return Result;
  };

  // Hierarchical module roots take precedence. They map every file below the
  // root to the module path derived from its relative path, so unqualified
  // imports and explicit hierarchical imports agree on one module identity.
  for (const auto &Entry : ModuleRoots) {
    llvm::StringRef Name = Entry.getKey();
    if (ModulePath != Name &&
        !(ModulePath.starts_with(Name) && ModulePath.size() > Name.size() &&
          ModulePath[Name.size()] == '.'))
      continue;
    for (const PackageRoot &Root : Entry.getValue()) {
      llvm::StringRef RootPath = Root.Path;

      llvm::SmallString<256> Candidate(RootPath);
      llvm::sys::path::append(Candidate, Relative);
      llvm::sys::path::replace_extension(Candidate, ".pll");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return FinishRoot(Result, Name, RootPath);
      Candidate = RootPath;
      llvm::sys::path::append(Candidate, Relative);
      llvm::sys::path::replace_extension(Candidate, ".plli");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return FinishRoot(Result, Name, RootPath);
      if (!LocalHasDot) {
        for (llvm::StringRef RootFile : {"lib.pll", "root.pll", "lib.plli"}) {
          Candidate = RootPath;
          llvm::sys::path::append(Candidate, RootFile);
          if (std::string Result = TryCandidate(Candidate); !Result.empty())
            return FinishRoot(Result, Name, RootPath);
        }

        // A bare stem may live in any directory below the root. Import it only
        // when the package has exactly one match.
        llvm::SmallVector<std::string, 2> Matches;
        auto Collect = [&](llvm::StringRef Extension, size_t &Iterations) {
          std::error_code Error;
          for (llvm::sys::fs::recursive_directory_iterator It(RootPath, Error),
               End;
               !Error && It != End; It.increment(Error)) {
            if (++Iterations > 100000)
              break;
            if (!llvm::sys::fs::is_regular_file(It->path()))
              continue;
            llvm::StringRef Path = It->path();
            if (llvm::sys::path::extension(Path) != Extension ||
                llvm::sys::path::stem(Path) != Last)
              continue;
            Matches.push_back(Path.str());
            if (Matches.size() > 1)
              return;
          }
        };
        size_t Iterations = 0;
        Collect(".pll", Iterations);
        if (Matches.empty())
          Collect(".plli", Iterations);
        if (Matches.size() == 1)
          return FinishRoot(Matches.front(), Name, RootPath);
        if (Matches.size() > 1) {
          ImportResolution Result;
          Result.Path = Matches[0];
          Result.AmbiguousWith = Matches[1];
          return Result;
        }
      }
    }
  }

  // Package mappings.
  auto PackageIt = Packages.find(ModulePath.split('.').first);
  if (PackageIt != Packages.end())
    for (const PackageRoot &Package : PackageIt->second) {
      llvm::StringRef Root = Package.Path;
      if (!ModuleHasDot && Root.ends_with(".plli"))
        return Finish(Root);
      llvm::SmallString<256> Candidate(Root);
      llvm::sys::path::append(Candidate, "src");
      llvm::sys::path::append(Candidate, Relative);
      llvm::sys::path::replace_extension(Candidate, ".pll");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return Finish(Result);
      Candidate = Root;
      llvm::sys::path::append(Candidate, Relative);
      llvm::sys::path::replace_extension(Candidate, ".pll");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return Finish(Result);
      if (!ModuleHasDot) {
        Candidate = Root;
        llvm::sys::path::append(Candidate, "src");
        llvm::sys::path::append(Candidate, "lib.pll");
        if (std::string Result = TryCandidate(Candidate); !Result.empty())
          return Finish(Result);
        Candidate = Root;
        llvm::sys::path::append(Candidate, "src");
        llvm::sys::path::append(Candidate, "root.pll");
        if (std::string Result = TryCandidate(Candidate); !Result.empty())
          return Finish(Result);
        Candidate = Root;
        llvm::sys::path::append(Candidate, "lib.plli");
        if (std::string Result = TryCandidate(Candidate); !Result.empty())
          return Finish(Result);
      }
      Candidate = Root;
      llvm::sys::path::append(Candidate, "src");
      llvm::sys::path::append(Candidate, Relative);
      llvm::sys::path::replace_extension(Candidate, ".plli");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return Finish(Result);
    }

  // Search paths.
  for (const std::string &Path : llvm::concat<const std::string>(
           OptsRef.SearchPaths, OptsRef.SystemSearchPaths)) {
    llvm::StringRef Directory = Path;
    llvm::SmallString<256> Candidate(Directory);
    llvm::sys::path::append(Candidate, Relative);
    llvm::sys::path::replace_extension(Candidate, ".pll");
    if (std::string Result = TryCandidate(Candidate); !Result.empty())
      return Finish(Result);
    // A dot-free local path resolves to the same file through Relative and
    // Last, so only probe the Last spelling when it differs.
    if (Relative != Last) {
      Candidate = Directory;
      llvm::sys::path::append(Candidate, Last);
      llvm::sys::path::replace_extension(Candidate, ".pll");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return Finish(Result);
    }
    Candidate = Directory;
    llvm::sys::path::append(Candidate, Last);
    llvm::sys::path::replace_extension(Candidate, ".plli");
    if (std::string Result = TryCandidate(Candidate); !Result.empty())
      return Finish(Result);
    if (!ModuleHasDot) {
      Candidate = Directory;
      llvm::sys::path::append(Candidate, "lib.pll");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return Finish(Result);
      Candidate = Directory;
      llvm::sys::path::append(Candidate, "lib.plli");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return Finish(Result);
    }
  }

  // Relative to the importer.
  llvm::SmallString<256> Candidate(ImporterDir);
  llvm::sys::path::append(Candidate, Last);
  llvm::sys::path::replace_extension(Candidate, ".pll");
  if (std::string Result = TryCandidate(Candidate); !Result.empty())
    return Finish(Result);
  if (Relative != Last) {
    Candidate = ImporterDir;
    llvm::sys::path::append(Candidate, Relative);
    llvm::sys::path::replace_extension(Candidate, ".pll");
    if (std::string Result = TryCandidate(Candidate); !Result.empty())
      return Finish(Result);
  }
  return {};
}

uint64_t ModuleCompiler::sourceHash(llvm::StringRef Path) {
  auto BufferOrErr = llvm::MemoryBuffer::getFile(Path);
  if (!BufferOrErr)
    return 0;
  return hashContents((*BufferOrErr)->getBuffer());
}

const std::string &
ModuleCompiler::cacheKeyDigest(llvm::StringRef ModulePath) const {
  if (CacheKeyDigestReady && CacheKeyModulePath == ModulePath)
    return CacheKeyDigest;
  uint64_t ConfigurationHash = llvm::hash_value(
      (cacheConfiguration() + "|" + ModulePath.str() + "|" + targetTriple() +
       "|" + DataLayout + "|" + std::string(pllvm::version())));
  CacheKeyDigest = llvm::utohexstr(ConfigurationHash);
  CacheKeyModulePath = ModulePath.str();
  CacheKeyDigestReady = true;
  return CacheKeyDigest;
}

llvm::SmallString<256>
ModuleCompiler::cachePath(llvm::StringRef Canonical, llvm::StringRef ModulePath,
                          llvm::StringRef Suffix,
                          uint64_t SourceHashValue) const {
  llvm::SmallString<256> Result(OptsRef.CacheDir);
  if (Result.empty())
    return Result;
  llvm::SmallString<256> Encoded(Canonical);
  for (char &C : Encoded) {
    if (C == '/' || C == '\\')
      C = '_';
  }
  llvm::sys::path::append(Result, Encoded);
  Result += "." + llvm::Twine(SourceHashValue).str();
  Result += ".";
  Result += cacheKeyDigest(ModulePath);
  Result += Suffix;
  return Result;
}

const std::string &ModuleCompiler::targetTriple() const {
  if (!TargetTripleReady) {
    TargetTripleCache = OptsRef.Target;
    if (TargetTripleCache.empty())
      TargetTripleCache = llvm::sys::getDefaultTargetTriple();
    TargetTripleReady = true;
  }
  return TargetTripleCache;
}

const std::string &ModuleCompiler::expandedTargetFeatures() const {
  if (!ExpandedFeaturesReady) {
    ExpandedFeaturesCache = expandTargetFeatures(
        targetTriple(), OptsRef.TargetCPU, OptsRef.TargetFeatures);
    ExpandedFeaturesReady = true;
  }
  return ExpandedFeaturesCache;
}

const Config &ModuleCompiler::moduleConfig() const {
  if (!ModuleConfigCache) {
    Config Configuration;
    Configuration.setTarget(targetTriple());
    Configuration.setTargetCPU(OptsRef.TargetCPU);
    Configuration.setTargetFeatures(expandedTargetFeatures());
    for (const std::string &Definition : OptsRef.CFG) {
      size_t Equals = Definition.find('=');
      if (Equals == std::string::npos) {
        Configuration.define(Definition);
        continue;
      }
      llvm::StringRef Name = llvm::StringRef(Definition).take_front(Equals);
      llvm::StringRef Value =
          llvm::StringRef(Definition).drop_front(Equals + 1);
      if (Name == "feature")
        Configuration.defineFeature(Value);
      else
        Configuration.define(Name, Value);
    }
    ModuleConfigCache = std::move(Configuration);
  }
  return *ModuleConfigCache;
}

unsigned ModuleCompiler::dwarfVersion() const {
  if (!DwarfVersionReady) {
    if (!OptsRef.DwarfVersion.empty()) {
      unsigned Version = 4;
      llvm::StringRef(OptsRef.DwarfVersion).getAsInteger(10, Version);
      DwarfVersionCache = Version;
    }
    DwarfVersionReady = true;
  }
  return DwarfVersionCache;
}

uint16_t ModuleCompiler::defaultFastMathFlags() const {
  if (!DefaultFastMathFlagsReady) {
    uint16_t Flags = 0;
    llvm::SmallVector<llvm::StringRef, 8> Parts;
    llvm::StringRef(OptsRef.DefaultFastMath).split(Parts, ',');
    for (llvm::StringRef Part : Parts) {
      Part = Part.trim();
      if (Part == "fast")
        Flags |= 0x7f;
      else if (Part == "nnan")
        Flags |= 1 << 1;
      else if (Part == "ninf")
        Flags |= 1 << 2;
      else if (Part == "nsz")
        Flags |= 1 << 3;
      else if (Part == "arcp")
        Flags |= 1 << 4;
      else if (Part == "contract")
        Flags |= 1 << 5;
      else if (Part == "afn")
        Flags |= 1 << 6;
      else if (Part == "reassoc")
        Flags |= 1;
    }
    DefaultFastMathFlagsCache = Flags;
    DefaultFastMathFlagsReady = true;
  }
  return DefaultFastMathFlagsCache;
}

const std::string &ModuleCompiler::cacheConfiguration() const {
  if (CacheConfigurationReady)
    return CacheConfiguration;
  CacheConfigurationReady = true;
  std::string &Configuration = CacheConfiguration;
  for (const std::string &Cfg : OptsRef.CFG) {
    if (!Configuration.empty())
      Configuration += ",";
    Configuration += Cfg;
  }
  if (OptsRef.PgoGenerate)
    Configuration += ";pgo=generate";
  if (!OptsRef.PgoUse.empty())
    Configuration += ";pgo-use=" + llvm::utohexstr(sourceHash(OptsRef.PgoUse));
  if (!OptsRef.PgoSample.empty())
    Configuration +=
        ";pgo-sample=" + llvm::utohexstr(sourceHash(OptsRef.PgoSample));
  if (OptsRef.PgoContextSensitive)
    Configuration += ";pgo-cs";
  Configuration += ";target-cpu=" + OptsRef.TargetCPU;
  Configuration += ";target-features=" + OptsRef.TargetFeatures;
  Configuration += ";tune-cpu=" + OptsRef.TuneCPU;
  if (OptsRef.DebugInfo)
    Configuration += ";debug";
  if (OptsRef.DebugLineTablesOnly)
    Configuration += ";line-tables";
  if (OptsRef.DebugPubnames)
    Configuration += ";pubnames";
  if (OptsRef.DebugCodeView)
    Configuration += ";codeview";
  if (OptsRef.SplitDwarf)
    Configuration += ";split-dwarf";
  if (!OptsRef.SplitDwarfKind.empty())
    Configuration += ";split-debuginfo=" + OptsRef.SplitDwarfKind;
  if (!OptsRef.DebugCompression.empty())
    Configuration += ";debug-compression=" + OptsRef.DebugCompression;
  if (!OptsRef.DwarfVersion.empty())
    Configuration += ";dwarf-version=" + OptsRef.DwarfVersion;
  if (OptsRef.DefaultNounwind)
    Configuration += ";default-nounwind";
  if (OptsRef.DefaultNoundef)
    Configuration += ";default-noundef";
  if (!OptsRef.DefaultFastMath.empty())
    Configuration += ";default-fast-math=" + OptsRef.DefaultFastMath;
  if (!OptsRef.OptLevel.empty())
    Configuration += ";opt=" + OptsRef.OptLevel;
  if (!OptsRef.CodegenUnits.empty())
    Configuration += ";codegen-units=" + OptsRef.CodegenUnits;
  if (OptsRef.Freestanding)
    Configuration += ";freestanding";
  for (const std::string &Sanitizer : OptsRef.Sanitizers)
    Configuration += ";sanitize=" + Sanitizer;
  if (!OptsRef.PathRemaps.empty()) {
    std::string Remaps;
    for (const std::string &Remap : OptsRef.PathRemaps) {
      if (!Remaps.empty())
        Remaps += "\0";
      Remaps += Remap;
    }
    Configuration +=
        ";path-remaps=" + llvm::utohexstr(llvm::hash_value(Remaps));
  }
  if (!OptsRef.DebugCompilationDir.empty())
    Configuration +=
        ";debug-compilation-dir=" +
        llvm::utohexstr(llvm::hash_value(OptsRef.DebugCompilationDir));
  return Configuration;
}

bool ModuleCompiler::checkDuplicateExternalSymbols() {
  llvm::StringMap<llvm::StringRef> Definitions;
  auto Check = [&](llvm::StringRef Name, semir::Linkage Linkage,
                   bool IsDeclaration, llvm::StringRef Module) {
    if (Name.empty() || IsDeclaration || Linkage != semir::Linkage::External)
      return true;
    auto [It, Inserted] = Definitions.try_emplace(Name, Module);
    if (Inserted)
      return true;
    Diagnostics.report(DiagnosticID::err_duplicate_symbol, SourceLocation(),
                       {demangle(Name), It->second.str(), Module.str()});
    return false;
  };
  for (const auto &UnitPtr : Units) {
    if (!UnitPtr->Interface)
      continue;
    const semir::Module &Module = *UnitPtr->Interface;
    for (const semir::Function &Function : Module.Functions)
      if (!Check(Module.Names.get(Function.Name), Function.Link,
                 Function.IsDeclaration, UnitPtr->ModulePath))
        return false;
    for (const semir::Global &Global : Module.Globals)
      if (!Check(Module.Names.get(Global.Name), Global.Link,
                 Global.IsDeclaration, UnitPtr->ModulePath))
        return false;
    for (const semir::Alias &Alias : Module.Aliases)
      if (!Check(Module.Names.get(Alias.Name), Alias.Link, false,
                 UnitPtr->ModulePath))
        return false;
  }
  return true;
}

namespace {

struct MacroSource {
  std::string Name;
  std::string Text;
  std::string Display;
  uint32_t Line = 0;
};

} // namespace

static llvm::SmallVector<MacroSource, 0>
collectMacroSources(const TokenizedBuffer &Tokens) {
  llvm::SmallVector<MacroSource, 0> Result;
  for (uint32_t I = 0; I + 1 < Tokens.size(); ++I) {
    const Token &CurrentToken = Tokens.getToken(TokenIndex(I));
    if (CurrentToken.Kind != TokenKind::Identifier ||
        Tokens.getSpelling(TokenIndex(I)) != "macro")
      continue;
    const Token &NameToken = Tokens.getToken(TokenIndex(I + 1));
    if (NameToken.Kind != TokenKind::GlobalName)
      continue;
    uint32_t Open = I + 2;
    while (Open < Tokens.size() &&
           Tokens.getToken(TokenIndex(Open)).Kind != TokenKind::LBrace)
      ++Open;
    if (Open >= Tokens.size())
      continue;
    unsigned Depth = 0;
    uint32_t Close = Open;
    for (; Close < Tokens.size(); ++Close) {
      TokenKind Kind = Tokens.getToken(TokenIndex(Close)).Kind;
      if (Kind == TokenKind::LBrace)
        ++Depth;
      else if (Kind == TokenKind::RBrace) {
        if (--Depth == 0)
          break;
      }
    }
    if (Close >= Tokens.size())
      continue;
    MacroSource Source;
    Source.Name = Tokens.getSpelling(TokenIndex(I + 1)).drop_front().str();
    Source.Line = Tokens.getLine(TokenIndex(I));
    uint32_t PreviousLine = 0;
    for (uint32_t J = I; J <= Close; ++J) {
      TokenIndex Index(J);
      uint32_t Line = Tokens.getLine(Index);
      if (!Source.Text.empty())
        Source.Text += Line != PreviousLine ? '\n' : ' ';
      Source.Text += Tokens.getSpelling(Index).str();
      PreviousLine = Line;
    }
    Result.push_back(std::move(Source));
    I = Close;
  }
  return Result;
}

static std::unique_ptr<MetaExports>
buildCachedMetaExports(ModuleUnit &Unit, semir::Module &Module,
                       SourceManager &SourceManager,
                       DiagnosticEngine &Diagnostics) {
  auto Exports = std::make_unique<MetaExports>();
  for (const semir::MetaItem &Item : Module.MetaItems) {
    if (Item.Text.empty() || Item.Kind == semir::MetaItemKind::Template)
      continue;
    FileID File = SourceManager.addBuffer(
        ("<cache>." + Module.Names.get(Item.Name)).str(), Item.Text);
    TokenizedBuffer Tokens = Lexer::tokenize(SourceManager, File, Diagnostics);
    auto Buffer = std::make_unique<TokenizedBuffer>(std::move(Tokens));
    TokenIndex NameIndex;
    TokenIndex ParamsBegin;
    TokenIndex ParamsEnd;
    TokenIndex BodyOpen;
    TokenIndex BodyClose;
    unsigned Depth = 0;
    for (uint32_t I = 0; I != Buffer->size(); ++I) {
      TokenIndex Index(I);
      const Token &CurrentToken = Buffer->getToken(Index);
      if (!NameIndex.isValid() && CurrentToken.Kind == TokenKind::GlobalName) {
        llvm::StringRef Spelling = Buffer->getSpelling(Index);
        if (Spelling.drop_front() == Module.Names.get(Item.Name))
          NameIndex = Index;
        continue;
      }
      if (!NameIndex.isValid())
        continue;
      if (!ParamsBegin.isValid() && CurrentToken.Kind == TokenKind::LParen) {
        ParamsBegin = Index;
        Depth = 1;
        continue;
      }
      if (ParamsBegin.isValid() && !ParamsEnd.isValid()) {
        if (CurrentToken.Kind == TokenKind::LParen)
          ++Depth;
        else if (CurrentToken.Kind == TokenKind::RParen) {
          if (--Depth == 0)
            ParamsEnd = Index;
        }
        continue;
      }
      if (ParamsEnd.isValid() && !BodyOpen.isValid() &&
          CurrentToken.Kind == TokenKind::LBrace) {
        BodyOpen = Index;
        Depth = 1;
        continue;
      }
      if (BodyOpen.isValid() && !BodyClose.isValid()) {
        if (CurrentToken.Kind == TokenKind::LBrace)
          ++Depth;
        else if (CurrentToken.Kind == TokenKind::RBrace) {
          if (--Depth == 0) {
            BodyClose = Index;
            break;
          }
        }
      }
    }
    if (!NameIndex.isValid() || !ParamsBegin.isValid() ||
        !ParamsEnd.isValid() || !BodyOpen.isValid() || !BodyClose.isValid())
      continue;
    if (Item.Kind == semir::MetaItemKind::MetaFunction) {
      MetaFunctionDefinition Definition;
      Definition.Name = Module.Names.get(Item.Name).str();
      Definition.Tokens = Buffer.get();
      Definition.Begin = TokenIndex(0);
      Definition.End = BodyClose;
      Definition.ParamsBegin = TokenIndex(ParamsBegin.getRawEncoding() + 1);
      Definition.ParamsEnd = TokenIndex(ParamsEnd.getRawEncoding() - 1);
      Definition.BodyOpen = BodyOpen;
      Definition.BodyClose = BodyClose;
      Exports->MetaFunctions.try_emplace(Definition.Name,
                                         std::move(Definition));
    } else if (Item.Kind == semir::MetaItemKind::ProcMacro) {
      ProcMacroDefinition Definition;
      Definition.Name = Module.Names.get(Item.Name).str();
      Definition.Tokens = Buffer.get();
      Definition.Begin = TokenIndex(0);
      Definition.End = BodyClose;
      Definition.ParamsBegin = TokenIndex(ParamsBegin.getRawEncoding() + 1);
      Definition.ParamsEnd = TokenIndex(ParamsEnd.getRawEncoding() - 1);
      Definition.BodyOpen = BodyOpen;
      Definition.BodyClose = BodyClose;
      Exports->ProcMacros.try_emplace(Definition.Name, std::move(Definition));
    }
    Unit.MetaBuffers.push_back(std::move(Buffer));
  }
  return Exports;
}

ModuleUnit *ModuleCompiler::compile(llvm::StringRef Path,
                                    llvm::StringRef ModulePath, bool AllowCache,
                                    bool InterfaceOnly) {
  // Cached objects are produced once and reused without running a compiler, so
  // they cannot reproduce the remarks requested for this invocation.
  if (wantsOptimizationRemarks(OptsRef))
    AllowCache = false;
  bool BuiltinLibc = libc::isLibcPackage(Path);
  std::string Canonical;
  std::string InterfacePath;
  if (BuiltinLibc) {
    Canonical = Path.str();
  } else {
    const ResolvedSource &Resolved = resolveSource(Path);
    Canonical = Resolved.Canonical;
    InterfacePath = Resolved.InterfacePath;
  }
  std::string ModulePathText = ModulePath.str();
  if (!InterfacePath.empty()) {
    if (auto It = ByPath.find(Canonical); It != ByPath.end()) {
      if (It->second->InProgress) {
        Diagnostics.report(DiagnosticID::err_import_cycle, SourceLocation(),
                           {ModulePath.str()});
        return nullptr;
      }
      return It->second;
    }
    auto BufferOrErr = llvm::MemoryBuffer::getFile(InterfacePath);
    if (!BufferOrErr) {
      Diagnostics.report(DiagnosticID::err_invalid_interface, SourceLocation(),
                         {InterfacePath, BufferOrErr.getError().message()});
      return nullptr;
    }
    llvm::StringRef Text = (*BufferOrErr)->getBuffer();
    if (!semir::interfaceIsCompatible(Text, ModulePath, targetTriple(),
                                      DataLayout, cacheConfiguration(),
                                      /*RequireConfiguration=*/false)) {
      Diagnostics.report(DiagnosticID::err_invalid_interface, SourceLocation(),
                         {InterfacePath, "incompatible target, configuration, "
                                         "or interface version"});
      return nullptr;
    }
    auto InterfaceOrErr = semir::readInterface(Text);
    if (!InterfaceOrErr) {
      Diagnostics.report(
          DiagnosticID::err_invalid_interface, SourceLocation(),
          {InterfacePath, llvm::toString(InterfaceOrErr.takeError())});
      return nullptr;
    }
    auto UnitOwned = std::make_unique<ModuleUnit>();
    ModuleUnit &Unit = *UnitOwned;
    Unit.Path = Canonical;
    Unit.ModulePath = ModulePath.str();
    Unit.Interface = std::move(*InterfaceOrErr);
    Unit.Interface->ModulePath = Unit.ModulePath;
    Unit.FromInterface = true;
    Unit.CacheHash = Unit.Interface->CacheHash;
    Unit.CompileTimeExports = buildCachedMetaExports(
        Unit, *Unit.Interface, SourceManagerRef, Diagnostics);
    Unit.InProgress = false;
    Unit.Compiled = true;
    ModuleUnit *UnitPtr = UnitOwned.get();
    Units.push_back(std::move(UnitOwned));
    ByPath[Canonical] = UnitPtr;
    return UnitPtr;
  }
  if (!BuiltinLibc) {
    std::string PathError;
    if (!validateModulePath(ModulePathText, PathError)) {
      Diagnostics.report(DiagnosticID::err_invalid_module_path,
                         SourceLocation(),
                         {ModulePathText + " (" + PathError + ")"});
      return nullptr;
    }
    llvm::StringRef Stem = llvm::sys::path::stem(Path);
    llvm::StringRef Last = llvm::StringRef(ModulePathText).rsplit('.').second;
    if (Last.empty())
      Last = ModulePathText;
    // A file stem can contain dots. The derived module path is then the whole
    // stem, while an explicit package path ends with it after a dot.
    bool MatchesStem = Last == Stem;
    if (!MatchesStem && llvm::StringRef(ModulePathText).ends_with(Stem)) {
      size_t Prefix = ModulePathText.size() - Stem.size();
      MatchesStem = Prefix == 0 || ModulePathText[Prefix - 1] == '.';
    }
    if (!isRootFileStem(Stem) && !MatchesStem) {
      Diagnostics.report(DiagnosticID::err_module_stem, SourceLocation(),
                         {ModulePathText, Stem.str()});
      return nullptr;
    }
  }

  auto ModuleIt = ModuleSources.find(ModulePathText);
  if (ModuleIt != ModuleSources.end() && ModuleIt->second != Canonical) {
    Diagnostics.report(DiagnosticID::err_duplicate_module, SourceLocation(),
                       {ModulePathText, ModuleIt->second, Canonical});
    return nullptr;
  }
  auto SourceIt = SourceModules.find(Canonical);
  if (SourceIt != SourceModules.end() && SourceIt->second != ModulePathText) {
    Diagnostics.report(DiagnosticID::err_module_identity, SourceLocation(),
                       {Canonical, SourceIt->second, ModulePathText});
    return nullptr;
  }
  ModuleSources[ModulePathText] = Canonical;
  SourceModules[Canonical] = ModulePathText;

  if (auto It = ByPath.find(Canonical); It != ByPath.end()) {
    if (It->second->InProgress) {
      Diagnostics.report(DiagnosticID::err_import_cycle, SourceLocation(),
                         {ModulePath.str()});
      return nullptr;
    }
    return It->second;
  }

  auto UnitOwned = std::make_unique<ModuleUnit>();
  ModuleUnit &Unit = *UnitOwned;
  Unit.Path = Canonical;
  Unit.ModulePath = ModulePath.str();
  Unit.InProgress = true;
  Units.push_back(std::move(UnitOwned));
  ByPath[Canonical] = &Unit;

  llvm::StringRef Source;
  FileID File;
  if (BuiltinLibc) {
    Source = libc::getLibcPackageSource(Path);
    if (Source.empty()) {
      Diagnostics.report(DiagnosticID::err_unknown_libc_area, SourceLocation(),
                         {Path.str()});
      return nullptr;
    }
    File = SourceManagerRef.addBuffer(Canonical, Source);
  } else {
    auto FileOrErr = SourceManagerRef.addFile(Canonical);
    if (!FileOrErr) {
      llvm::errs() << "pllvm: " << llvm::toString(FileOrErr.takeError())
                   << '\n';
      return nullptr;
    }
    File = *FileOrErr;
    Source = SourceManagerRef.getBuffer(File);
  }
  // Hash the source already loaded into the source manager instead of reading
  // the file a second time.
  uint64_t CacheSourceHash =
      BuiltinLibc ? static_cast<uint64_t>(llvm::hash_value(Source))
                  : hashContents(Source);
  TokenizedBuffer Tokens = Lexer::tokenize(SourceManagerRef, File, Diagnostics);
  Tokens =
      pruneConditionalTokens(std::move(Tokens), moduleConfig(), Diagnostics);
  bool CacheDependencies = !OptsRef.EmitLLVM && !OptsRef.EmitLLVMText &&
                           !OptsRef.EmitAsm && !OptsRef.EmitObj &&
                           !OptsRef.Compile && OptsRef.LTO.empty();
  llvm::SmallVector<MacroSource, 0> LocalMacroSources =
      BuiltinLibc ? llvm::SmallVector<MacroSource, 0>()
                  : collectMacroSources(Tokens);
  llvm::SmallVector<MacroSource, 0> ImportedMacroSources;
  llvm::SmallVector<ImportSpec, 0> ProbeImports;
  llvm::SmallVector<SourceLocation, 0> ProbePlacementWarnings;
  std::optional<ExpandedTokens> ExpandedHolder;
  std::unique_ptr<ParsedFile> ProbeStorage;
  bool ReuseProbe = false;
  bool Relexed = false;
  llvm::StringRef CurrentPackage = packageNameFor(ModulePathText, Canonical);
  if (!BuiltinLibc) {
    TokenizedBuffer ProbeTokens = Tokens;
    DiagnosticEngine ProbeDiagnostics(SourceManagerRef);
    ParsedFile Probe = Parser::parseTokens(
        SourceManagerRef, std::move(ProbeTokens), ProbeDiagnostics);
    ProbeImports = collectImports(Probe, false, &ProbePlacementWarnings);
    for (ImportSpec &Spec : ProbeImports) {
      if (libc::isLibcPackage(Spec.Path))
        continue;
      std::string FullPath = Spec.Path;
      std::string LocalPath = Spec.Path;
      if (llvm::StringRef(Spec.Path).contains('.')) {
        llvm::StringRef Prefix = llvm::StringRef(Spec.Path).split('.').first;
        if (isMappedPackage(Prefix) || Prefix == CurrentPackage) {
          LocalPath = llvm::StringRef(Spec.Path).drop_front(Prefix.size() + 1);
        } else if (!CurrentPackage.empty()) {
          FullPath = (llvm::Twine(CurrentPackage) + "." + Spec.Path).str();
        }
      } else if (!CurrentPackage.empty() && !isMappedPackage(Spec.Path)) {
        FullPath = (llvm::Twine(CurrentPackage) + "." + Spec.Path).str();
      }
      ImportResolution Resolved = resolveImport(Canonical, FullPath, LocalPath);
      if (Resolved.Path.empty() && Resolved.AmbiguousWith.empty() &&
          FullPath != Spec.Path)
        Resolved = resolveImport(Canonical, Spec.Path, Spec.Path);
      Spec.ResolvedPath = Resolved.Path;
      Spec.ResolvedModulePath = Resolved.ModulePath;
      Spec.AmbiguousWith = Resolved.AmbiguousWith;
      if (Spec.ResolvedPath.empty() || !Spec.AmbiguousWith.empty())
        continue;
      std::string ResolvedModulePath =
          Spec.ResolvedModulePath.empty() ? FullPath : Spec.ResolvedModulePath;
      ModuleUnit *Dependency = compile(Spec.ResolvedPath, ResolvedModulePath,
                                       CacheDependencies, !LinkMode);
      if (!Dependency || !Dependency->Interface)
        continue;
      for (const semir::MetaItem &Item : Dependency->Interface->MetaItems) {
        if (Item.Kind != semir::MetaItemKind::Macro || Item.Text.empty())
          continue;
        std::string MacroName =
            Dependency->Interface->Names.get(Item.Name).str();
        llvm::SmallVector<std::string, 4> Exposed;
        if (!Spec.Selected.empty()) {
          for (const auto &Selected : Spec.Selected)
            if (Selected.first == MacroName)
              Exposed.push_back(Selected.second.empty() ? Selected.first
                                                        : Selected.second);
        } else {
          Exposed.push_back(MacroName);
        }
        if (!Spec.Path.empty())
          Exposed.push_back(Spec.Path + "." + MacroName);
        if (!Spec.Alias.empty())
          Exposed.push_back(Spec.Alias + "." + MacroName);
        llvm::StringSet<> Seen;
        for (const std::string &Name : Exposed) {
          if (Name.empty() || !Seen.insert(Name).second)
            continue;
          MacroSource Source;
          Source.Name = Name;
          Source.Text = Item.Text;
          Source.Display =
              Item.Origin.empty() ? Dependency->ModulePath : Item.Origin;
          Source.Line = Item.OriginLine;
          std::string From = "@" + MacroName;
          std::string To = "@" + Name;
          size_t Position = Source.Text.find(From);
          if (Position != std::string::npos)
            Source.Text.replace(Position, From.size(), To);
          ImportedMacroSources.push_back(std::move(Source));
        }
      }
    }
    llvm::SmallVector<MacroOrigin, 0> Origins;
    if (!ImportedMacroSources.empty()) {
      std::string Combined = SourceManagerRef.getBuffer(File).str();
      for (const MacroSource &Source : ImportedMacroSources) {
        Combined += "\n";
        uint32_t Begin = static_cast<uint32_t>(Combined.size());
        Combined += Source.Text;
        std::string Display = Source.Display;
        if (Source.Line != 0)
          Display += ":" + std::to_string(Source.Line);
        Origins.push_back(
            {Begin, static_cast<uint32_t>(Combined.size()), Display});
      }
      FileID CombinedFile = SourceManagerRef.addBuffer(
          SourceManagerRef.getDisplayName(File), Combined);
      Tokens = Lexer::tokenize(SourceManagerRef, CombinedFile, Diagnostics);
      Relexed = true;
    }
    ExpandedHolder = expandHygienicMacros(std::move(Tokens), Diagnostics,
                                          Origins, DataLayout);
    // The probe parse is discarded when it produced diagnostics; the final
    // parse must report them. Otherwise it is a valid parse of the same token
    // stream whenever expansion left the stream untouched.
    ReuseProbe = ProbeDiagnostics.getDiagnostics().empty();
    ProbeStorage = std::make_unique<ParsedFile>(std::move(Probe));
  } else {
    ExpandedHolder =
        expandHygienicMacros(std::move(Tokens), Diagnostics, {}, DataLayout);
  }
  ExpandedTokens Expanded = std::move(*ExpandedHolder);
  std::unique_ptr<ParsedFile> Parsed;
  // The probe parsed the same token stream when expansion left it untouched,
  // so its imports are also the imports of the final parse.
  bool ReusedParse = ReuseProbe && !Relexed && Expanded.Unchanged;
  if (ReusedParse)
    Parsed = std::move(ProbeStorage);
  else
    Parsed = std::make_unique<ParsedFile>(
        Parser::parseTokens(SourceManagerRef, std::move(Expanded.Tokens),
                            Diagnostics, Expanded.Insertions));
  if (Diagnostics.hasErrors())
    return nullptr;
  Unit.Parsed = std::move(Parsed);

  if (!OptsRef.CacheDir.empty()) {
    llvm::SmallVector<CHeaderSet, 2> CHeaderSets;
    collectImportCHeaders(*Unit.Parsed, CHeaderSets);
    if (!CHeaderSets.empty()) {
      codegen::CImportOptions COptions;
      COptions.TargetTriple = targetTriple();
      llvm::SmallString<256> CSourcePath(Canonical);
      llvm::sys::path::remove_filename(CSourcePath);
      COptions.SourceDirectory = CSourcePath.str().str();
      COptions.IncludePaths.reserve(OptsRef.SearchPaths.size() +
                                    OptsRef.CIncludePaths.size());
      COptions.IncludePaths.assign(OptsRef.SearchPaths.begin(),
                                   OptsRef.SearchPaths.end());
      COptions.IncludePaths.append(OptsRef.CIncludePaths.begin(),
                                   OptsRef.CIncludePaths.end());
      COptions.SystemIncludePaths.assign(OptsRef.SystemSearchPaths.begin(),
                                         OptsRef.SystemSearchPaths.end());
      COptions.Defines.assign(OptsRef.CDefines.begin(), OptsRef.CDefines.end());
      COptions.Standard = OptsRef.CStandard;
      for (llvm::ArrayRef<std::string> CHeaders : CHeaderSets) {
        uint64_t CHash =
            codegen::CImporter::headerSetFingerprint(COptions, CHeaders);
        if (CHash != 0)
          CacheSourceHash = llvm::hash_combine(CacheSourceHash, CHash);
      }
    }
  }

  llvm::SmallVector<ImportedModule, 0> Interfaces;
  llvm::SmallVector<ImportSpec, 0> Imports;
  if (ReusedParse) {
    Imports = std::move(ProbeImports);
    for (SourceLocation Location : ProbePlacementWarnings)
      Diagnostics.report(DiagnosticID::warn_import_placement, Location);
  } else {
    Imports = collectImports(*Unit.Parsed, true);
  }
  for (const ImportSpec &Spec : Imports) {
    if (libc::isLibcPackage(Spec.Path)) {
      llvm::Triple ParsedTriple(targetTriple());
      if (OptsRef.Freestanding ||
          ParsedTriple.getOS() == llvm::Triple::UnknownOS) {
        Diagnostics.report(
            DiagnosticID::err_c_abi, Spec.Location,
            {"the pllvm.libc package is not available for freestanding "
             "targets"});
        return nullptr;
      }
      ModuleUnit *Dependency =
          compile(Spec.Path, Spec.Path, !OptsRef.CacheDir.empty(), true);
      if (!Dependency)
        return nullptr;
      ImportedModule Imported;
      Imported.Module = Dependency->Interface.get();
      Imported.Location = Spec.Location;
      Imported.Range = Spec.Range;
      Imported.Path = Spec.Path;
      Imported.Alias = Spec.Alias;
      Imported.Selected.append(Spec.Selected.begin(), Spec.Selected.end());
      Imported.SelectedRanges.append(Spec.SelectedRanges.begin(),
                                     Spec.SelectedRanges.end());
      Imported.Glob = Spec.Glob;
      Imported.FromInterface = Dependency->FromInterface;
      Interfaces.push_back(std::move(Imported));
      continue;
    }
    std::string FullPath = Spec.Path;
    std::string LocalPath = Spec.Path;
    if (llvm::StringRef(Spec.Path).contains('.')) {
      llvm::StringRef Prefix = llvm::StringRef(Spec.Path).split('.').first;
      if (isMappedPackage(Prefix) || Prefix == CurrentPackage) {
        LocalPath = llvm::StringRef(Spec.Path).drop_front(Prefix.size() + 1);
      } else if (!CurrentPackage.empty()) {
        FullPath = (llvm::Twine(CurrentPackage) + "." + Spec.Path).str();
      }
    } else if (!CurrentPackage.empty() && !isMappedPackage(Spec.Path)) {
      FullPath = (llvm::Twine(CurrentPackage) + "." + Spec.Path).str();
    }
    ImportResolution Resolved;
    if (ReusedParse) {
      Resolved.Path = Spec.ResolvedPath;
      Resolved.ModulePath = Spec.ResolvedModulePath;
      Resolved.AmbiguousWith = Spec.AmbiguousWith;
    } else {
      Resolved = resolveImport(Canonical, FullPath, LocalPath);
      if (Resolved.Path.empty() && Resolved.AmbiguousWith.empty() &&
          FullPath != Spec.Path)
        Resolved = resolveImport(Canonical, Spec.Path, Spec.Path);
    }
    if (!Resolved.AmbiguousWith.empty()) {
      Diagnostics.report(DiagnosticID::err_ambiguous_import, Spec.Location,
                         {Spec.Path, Resolved.Path, Resolved.AmbiguousWith});
      return nullptr;
    }
    if (Resolved.Path.empty()) {
      Diagnostics.report(DiagnosticID::err_import_not_found, Spec.Location,
                         {Spec.Path});
      return nullptr;
    }
    std::string ResolvedModulePath =
        Resolved.ModulePath.empty() ? FullPath : Resolved.ModulePath;
    ModuleUnit *Dependency = compile(Resolved.Path, ResolvedModulePath,
                                     CacheDependencies, !LinkMode);
    if (!Dependency)
      return nullptr;
    ImportedModule Imported;
    Imported.Module = Dependency->Interface.get();
    Imported.Meta = Dependency->CompileTimeExports.get();
    Imported.Location = Spec.Location;
    Imported.Range = Spec.Range;
    Imported.Path = Spec.Path;
    Imported.Alias = Spec.Alias;
    Imported.Selected.append(Spec.Selected.begin(), Spec.Selected.end());
    Imported.SelectedRanges.append(Spec.SelectedRanges.begin(),
                                   Spec.SelectedRanges.end());
    Imported.Glob = Spec.Glob;
    Imported.FromInterface = Dependency->FromInterface;
    Interfaces.push_back(std::move(Imported));
  }

  uint64_t CombinedHash = CacheSourceHash;
  for (const ImportedModule &Import : Interfaces)
    if (Import.Module && Import.Module->CacheHash != 0)
      CombinedHash = llvm::hash_combine(CombinedHash, Import.Module->CacheHash);
  Unit.CacheHash = CombinedHash;
  if (AllowCache && !OptsRef.CacheDir.empty()) {
    llvm::SmallString<256> InterfacePath =
        cachePath(Canonical, ModulePathText, ".plli", Unit.CacheHash);
    llvm::SmallString<256> ObjectPath =
        cachePath(Canonical, ModulePathText, ".o", Unit.CacheHash);
    if (llvm::sys::fs::exists(InterfacePath) &&
        (BuiltinLibc || llvm::sys::fs::exists(ObjectPath))) {
      auto BufferOrErr = llvm::MemoryBuffer::getFile(InterfacePath);
      if (BufferOrErr) {
        llvm::StringRef Text = (*BufferOrErr)->getBuffer();
        if (semir::interfaceIsCompatible(Text, ModulePathText, targetTriple(),
                                         DataLayout, cacheConfiguration())) {
          auto InterfaceOrErr = semir::readInterface(Text);
          if (InterfaceOrErr) {
            Unit.Interface = std::move(*InterfaceOrErr);
            Unit.FromInterface = true;
            Unit.CacheHash = Unit.Interface->CacheHash;
            Unit.CompileTimeExports = buildCachedMetaExports(
                Unit, *Unit.Interface, SourceManagerRef, Diagnostics);
            if (!BuiltinLibc)
              Unit.ObjectPath = ObjectPath.str().str();
            Unit.InProgress = false;
            Unit.Compiled = true;
            if (OptsRef.Verbose)
              llvm::errs() << "pllvm: cache hit for " << Canonical << "\n";
            return &Unit;
          }
          llvm::consumeError(InterfaceOrErr.takeError());
        }
      }
    }
  }

  SemaOptions SemaOptions;
  SemaOptions.TargetTriple = targetTriple();
  SemaOptions.DataLayout = DataLayout;
  SemaOptions.TargetCPU = OptsRef.TargetCPU;
  SemaOptions.TargetFeatures = expandedTargetFeatures();
  SemaOptions.TuneCPU = OptsRef.TuneCPU;
  SemaOptions.OptLevel = OptsRef.OptLevel;
  SemaOptions.ModulePath = ModulePath.str();
  llvm::SmallString<256> SourcePath(Canonical);
  llvm::sys::path::remove_filename(SourcePath);
  SemaOptions.SourceDirectory = SourcePath.str().str();
  SemaOptions.SourceFilename = SourceManagerRef.getDisplayName(File);
  SemaOptions.CIncludePaths.reserve(OptsRef.SearchPaths.size() +
                                    OptsRef.CIncludePaths.size());
  SemaOptions.CIncludePaths.assign(OptsRef.SearchPaths.begin(),
                                   OptsRef.SearchPaths.end());
  SemaOptions.CIncludePaths.append(OptsRef.CIncludePaths.begin(),
                                   OptsRef.CIncludePaths.end());
  SemaOptions.CSystemIncludePaths.assign(OptsRef.SystemSearchPaths.begin(),
                                         OptsRef.SystemSearchPaths.end());
  SemaOptions.CDefines.assign(OptsRef.CDefines.begin(), OptsRef.CDefines.end());
  SemaOptions.CStandard = OptsRef.CStandard;
  SemaOptions.CCacheDir = OptsRef.CacheDir;
  SemaOptions.Verbose = OptsRef.Verbose;
  SemaOptions.Config.append(OptsRef.CFG.begin(), OptsRef.CFG.end());
  SemaOptions.DefaultNounwind = OptsRef.DefaultNounwind;
  SemaOptions.DefaultNoundef = OptsRef.DefaultNoundef;
  SemaOptions.TemplateInstantiationDepth = OptsRef.TemplateDepth;
  SemaOptions.ImportedModules = std::move(Interfaces);

  Sema Sema(SourceManagerRef, *Unit.Parsed, Diagnostics, SemaOptions);
  auto SemaResult = Sema.run();
  if (!SemaResult) {
    llvm::consumeError(SemaResult.takeError());
    return nullptr;
  }
  Unit.Interface = std::make_unique<semir::Module>(std::move(*SemaResult));
  Unit.Interface->ModulePath = ModulePathText;
  Unit.Interface->TargetTriple = targetTriple();
  Unit.Interface->DataLayout = DataLayout;
  Unit.Interface->Configuration = cacheConfiguration();
  Unit.Interface->CacheHash = Unit.CacheHash;
  Unit.CompileTimeExports = Sema.takeMetaExports();
  for (const MacroSource &Source : LocalMacroSources) {
    semir::MetaItem Item;
    Item.Name = Unit.Interface->Names.add(Source.Name);
    Item.Kind = semir::MetaItemKind::Macro;
    Item.Text = Source.Text;
    Item.Origin = SourceManagerRef.getDisplayName(File);
    Item.OriginLine = Source.Line;
    Unit.Interface->MetaItems.push_back(std::move(Item));
  }
  if (InterfaceOnly) {
    if (BuiltinLibc && AllowCache && !OptsRef.CacheDir.empty()) {
      llvm::sys::fs::create_directories(OptsRef.CacheDir);
      llvm::SmallString<256> InterfacePath =
          cachePath(Canonical, ModulePathText, ".plli", Unit.CacheHash);
      std::error_code Ec;
      llvm::raw_fd_ostream InterfaceStream(InterfacePath, Ec,
                                           llvm::sys::fs::OF_None);
      if (!Ec) {
        semir::writeInterface(*Unit.Interface, Unit.ModulePath, targetTriple(),
                              DataLayout, cacheConfiguration(),
                              InterfaceStream);
      }
    }
    Unit.InProgress = false;
    Unit.Compiled = true;
    return &Unit;
  }

  LoweringOptions LoweringOptions;
  LoweringOptions.TargetTriple = targetTriple();
  LoweringOptions.DataLayout = DataLayout;
  LoweringOptions.ModuleName = ModulePath.str();
  LoweringOptions.SourceFilename = Canonical;
  LoweringOptions.TargetCPU = OptsRef.TargetCPU;
  LoweringOptions.TargetFeatures = OptsRef.TargetFeatures;
  LoweringOptions.TuneCPU = OptsRef.TuneCPU;
  LoweringOptions.DebugInfo = OptsRef.DebugInfo;
  LoweringOptions.DebugLineTablesOnly = OptsRef.DebugLineTablesOnly;
  LoweringOptions.DebugPubnames = OptsRef.DebugPubnames;
  LoweringOptions.DebugCodeView = OptsRef.DebugCodeView;
  LoweringOptions.SplitDwarf = OptsRef.SplitDwarf;
  LoweringOptions.DebugCompilationDir = OptsRef.DebugCompilationDir;
  if (OptsRef.SplitDwarf) {
    llvm::SmallString<256> DwoPath;
    if (AllowCache && !BuiltinLibc && !OptsRef.CacheDir.empty()) {
      DwoPath = cachePath(Canonical, ModulePathText, ".o", Unit.CacheHash);
      llvm::sys::path::replace_extension(DwoPath, "dwo");
    } else if (LinkMode) {
      DwoPath = OutputPath;
      llvm::sys::path::replace_extension(DwoPath, "");
      std::string Sanitized = ModulePathText;
      for (char &C : Sanitized)
        if (C == '.')
          C = '-';
      DwoPath += "." + Sanitized + ".dwo";
    } else {
      DwoPath = OutputPath;
      llvm::sys::path::replace_extension(DwoPath, "dwo");
    }
    Unit.SplitDwarfName = llvm::sys::path::filename(DwoPath).str();
    LoweringOptions.SplitDwarfFile = Unit.SplitDwarfName;
  }
  if (!OptsRef.DwarfVersion.empty())
    LoweringOptions.DwarfVersion = dwarfVersion();
  LoweringOptions.DefaultNounwind = OptsRef.DefaultNounwind;
  LoweringOptions.DefaultNoundef = OptsRef.DefaultNoundef;
  if (!OptsRef.DefaultFastMath.empty())
    LoweringOptions.DefaultFastMathFlags = defaultFastMathFlags();
  LoweringOptions.Diagnostics = &Diagnostics;
  LoweringOptions.Sources = &SourceManagerRef;
  if (!OptsRef.EmitIROnErrorPath.empty())
    LoweringOptions.EmitIROnError = OptsRef.EmitIROnErrorPath;
  else if (OptsRef.KeepIR)
    LoweringOptions.EmitIROnError = OutputPath + ".ll";
  auto ModuleOrErr = lowerToLLVM(*Unit.Interface, Context, LoweringOptions);
  if (!ModuleOrErr) {
    llvm::Error Error = ModuleOrErr.takeError();
    if (!Diagnostics.hasErrors())
      llvm::errs() << "pllvm: " << llvm::toString(std::move(Error)) << '\n';
    else
      llvm::consumeError(std::move(Error));
    return nullptr;
  }
  Unit.LLVM = std::move(*ModuleOrErr);
  codegen::applyTargetAttributes(*Unit.LLVM, makeTargetSettings(OptsRef));

  // For IR outputs the frontend applies PGO passes so the emitted IR carries
  // profile metadata. Object, assembly, and executable outputs leave PGO to
  // the clang driver, avoiding double instrumentation/use.
  const bool FrontendPgo = OptsRef.EmitLLVM || OptsRef.EmitLLVMText;
  if (FrontendPgo && (OptsRef.PgoGenerate || !OptsRef.PgoUse.empty() ||
                      !OptsRef.PgoSample.empty())) {
    llvm::LoopAnalysisManager LoopAnalyses;
    llvm::FunctionAnalysisManager FunctionAnalyses;
    llvm::CGSCCAnalysisManager CgsccAnalyses;
    llvm::ModuleAnalysisManager ModuleAnalyses;
    llvm::PassBuilder PassBuilder(Context);
    PassBuilder.registerModuleAnalyses(ModuleAnalyses);
    PassBuilder.registerCGSCCAnalyses(CgsccAnalyses);
    PassBuilder.registerFunctionAnalyses(FunctionAnalyses);
    PassBuilder.registerLoopAnalyses(LoopAnalyses);
    PassBuilder.crossRegisterProxies(LoopAnalyses, FunctionAnalyses,
                                     CgsccAnalyses, ModuleAnalyses);
    llvm::ModulePassManager PassManager;
    if (OptsRef.PgoGenerate) {
      PassManager.addPass(llvm::PGOInstrumentationGen(
          OptsRef.PgoContextSensitive ? llvm::PGOInstrumentationType::CSFDO
                                      : llvm::PGOInstrumentationType::FDO));
      PassManager.addPass(llvm::InstrProfilingLoweringPass());
    }
    if (!OptsRef.PgoUse.empty())
      PassManager.addPass(llvm::PGOInstrumentationUse(
          OptsRef.PgoUse, "", OptsRef.PgoContextSensitive));
    if (!OptsRef.PgoSample.empty()) {
      for (llvm::Function &Function : *Unit.LLVM)
        if (!Function.isDeclaration())
          Function.addFnAttr("use-sample-profile");
      PassManager.addPass(llvm::SampleProfileLoaderPass(OptsRef.PgoSample));
    }
    PassManager.run(*Unit.LLVM, ModuleAnalyses);
  }
  if (AllowCache && !OptsRef.CacheDir.empty()) {
    llvm::sys::fs::create_directories(OptsRef.CacheDir);
    llvm::SmallString<256> InterfacePath =
        cachePath(Canonical, ModulePathText, ".plli", Unit.CacheHash);
    std::error_code Ec;
    llvm::raw_fd_ostream InterfaceStream(InterfacePath, Ec,
                                         llvm::sys::fs::OF_None);
    if (!Ec) {
      semir::writeInterface(*Unit.Interface, Unit.ModulePath, targetTriple(),
                            DataLayout, cacheConfiguration(), InterfaceStream);
    }
    llvm::SmallString<256> ObjectPath =
        cachePath(Canonical, ModulePathText, ".o", Unit.CacheHash);
    codegen::EmissionSettings Settings = makeEmissionSettings(OptsRef);
    applyOutputKind(Settings, OptsRef, codegen::OutputKind::Object);
    Settings.StripDebugInfo = false;
    if (llvm::Error Error =
            codegen::writeModule(*Unit.LLVM, ObjectPath, Settings)) {
      llvm::consumeError(std::move(Error));
    } else {
      Unit.ObjectPath = ObjectPath.str().str();
    }
  }
  Unit.InProgress = false;
  Unit.Compiled = true;
  return &Unit;
}

static std::string
resolveInterfaceModule(llvm::StringRef Module,
                       llvm::ArrayRef<std::string> Packages) {
  for (const std::string &Mapping : Packages) {
    size_t Equals = Mapping.find('=');
    if (Equals == std::string::npos)
      continue;
    llvm::StringRef Name = llvm::StringRef(Mapping).take_front(Equals);
    llvm::StringRef Root = llvm::StringRef(Mapping).drop_front(Equals + 1);
    if (Module != Name &&
        !(Module.size() > Name.size() && Module.starts_with(Name) &&
          Module[Name.size()] == '.'))
      continue;
    llvm::StringRef Relative = Module.drop_front(Name.size());
    if (Relative.starts_with("."))
      Relative = Relative.drop_front();
    auto TryCandidate = [](llvm::StringRef Candidate) -> std::string {
      if (llvm::sys::fs::exists(Candidate))
        return Candidate.str();
      return {};
    };
    if (Relative.empty()) {
      if (Root.ends_with(".plli"))
        if (std::string Result = TryCandidate(Root); !Result.empty())
          return Result;
      llvm::SmallString<256> Candidate(Root);
      llvm::sys::path::append(Candidate, "lib.plli");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return Result;
      Candidate = Root;
      llvm::sys::path::append(Candidate, "src");
      llvm::sys::path::append(Candidate, "lib.plli");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return Result;
      Candidate = Root;
      llvm::sys::path::append(Candidate, "root.plli");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return Result;
    } else {
      llvm::SmallString<128> Path(Relative);
      for (char &C : Path)
        if (C == '.')
          C = '/';
      llvm::SmallString<256> Candidate(Root);
      llvm::sys::path::append(Candidate, "src", Path);
      llvm::sys::path::replace_extension(Candidate, ".plli");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return Result;
      Candidate = Root;
      llvm::sys::path::append(Candidate, Path);
      llvm::sys::path::replace_extension(Candidate, ".plli");
      if (std::string Result = TryCandidate(Candidate); !Result.empty())
        return Result;
    }
  }
  return {};
}

static int compileProgram(const Options &Opts, llvm::StringRef Input) {
  if (!Opts.Dialect.empty()) {
    unsigned Dialect = 0;
    if (llvm::StringRef(Opts.Dialect).getAsInteger(10, Dialect) ||
        Dialect != LLVM_VERSION_MAJOR) {
      llvm::errs() << "pllvm: source requires LLVM dialect " << Opts.Dialect
                   << ", but the compiler targets LLVM " << LLVM_VERSION_MAJOR
                   << '\n';
      return 1;
    }
  }
  SourceManager SourceManager;
  for (llvm::StringRef Path : Opts.SearchPaths)
    SourceManager.addSearchPath(Path);
  for (llvm::StringRef Path : Opts.SystemSearchPaths)
    SourceManager.addSearchPath(Path);
  for (llvm::StringRef Remap : Opts.PathRemaps) {
    size_t Equals = Remap.find('=');
    if (Equals != llvm::StringRef::npos)
      SourceManager.addPathRemap(Remap.take_front(Equals),
                                 Remap.drop_front(Equals + 1));
  }

  if (Input.ends_with(".plli")) {
    auto BufferOrErr = llvm::MemoryBuffer::getFile(Input);
    if (!BufferOrErr) {
      llvm::errs() << "pllvm: cannot read interface '" << Input << "'\n";
      return 1;
    }
    llvm::outs() << (*BufferOrErr)->getBuffer();
    return 0;
  }

  DiagnosticEngine Diagnostics(SourceManager);
  codegen::initializeTargets();
  auto MachineOrErr = codegen::createTargetMachine(
      makeTargetSettings(Opts), codegen::parseOptimizationLevel(Opts.OptLevel));
  if (!MachineOrErr) {
    llvm::errs() << "pllvm: " << llvm::toString(MachineOrErr.takeError())
                 << '\n';
    return 1;
  }
  std::string DataLayout =
      (*MachineOrErr)->createDataLayout().getStringRepresentation();
  std::string InterfaceDataLayout = DataLayout;
  std::string Output = defaultOutputPath(Input, Opts);
  bool Link = !Opts.Check && !Opts.EmitLLVM && !Opts.EmitLLVMText &&
              !Opts.EmitAsm && !Opts.EmitObj && !Opts.Compile;
  if ((Opts.EmitLLVM || Opts.EmitLLVMText) && wantsOptimizationRemarks(Opts)) {
    auto FormatOrErr = parseRemarkFormat(Opts);
    if (!FormatOrErr) {
      llvm::errs() << "pllvm: " << llvm::toString(FormatOrErr.takeError())
                   << '\n';
      return 1;
    }
    llvm::errs() << "pllvm: warning: optimization remarks and records require "
                    "object or assembly output; ignoring them for IR output\n";
  }
  ModuleCompiler Compiler(Opts, SourceManager, Diagnostics,
                          std::move(DataLayout), Output, Link);
  std::string ModulePath = Opts.ModulePath;
  if (ModulePath.empty()) {
    llvm::StringRef Stem = llvm::sys::path::stem(Input);
    ModulePath = Stem.str();
  }
  std::string InterfaceInput;
  if (Opts.Iface == "dump" && !llvm::sys::fs::exists(Input)) {
    InterfaceInput = resolveInterfaceModule(Input, Opts.Packages);
    if (!InterfaceInput.empty()) {
      ModulePath = Input.str();
      Input = InterfaceInput;
    }
  }
  ModuleUnit *MainUnit = Compiler.compile(Input, ModulePath, false, Opts.Check);
  if (!MainUnit || Diagnostics.hasErrors()) {
    Diagnostics.print(llvm::errs());
    return 1;
  }
  if (Diagnostics.getWarningCount() != 0)
    Diagnostics.print(llvm::errs());
  if (Opts.DumpParseTree) {
    if (MainUnit->Parsed)
      dumpParseTree(MainUnit->Parsed->Tokens, MainUnit->Parsed->Tree,
                    llvm::outs());
    return 0;
  }
  if (Opts.DumpSemIR) {
    semir::dumpSemIR(*MainUnit->Interface, llvm::outs());
    return 0;
  }
  if (!Opts.Iface.empty()) {
    if (Opts.Iface != "dump") {
      llvm::errs() << "pllvm: unknown iface command '" << Opts.Iface << "'\n";
      return 1;
    }
    const semir::Module &Interface = *MainUnit->Interface;
    llvm::outs() << "module " << ModulePath << "\n";
    for (const semir::ExportedType &Type : Interface.ExportedTypes)
      llvm::outs() << "type " << Interface.Names.get(Type.Name) << "\n";
    for (const semir::ExportedConstant &Constant : Interface.ExportedConstants)
      llvm::outs() << "constant " << Interface.Names.get(Constant.Name) << "\n";
    for (const semir::MetaItem &Item : Interface.MetaItems) {
      llvm::StringRef Kind = "function";
      if (Item.Kind == semir::MetaItemKind::Template)
        Kind = "template";
      else if (Item.Kind == semir::MetaItemKind::ProcMacro)
        Kind = "proc_macro";
      else if (Item.Kind == semir::MetaItemKind::Macro)
        Kind = "macro";
      llvm::outs() << "meta " << Kind << " " << Interface.Names.get(Item.Name)
                   << "\n";
    }
    for (const semir::Function &Function : Interface.Functions) {
      if (Function.IsImported || Function.Link == semir::Linkage::Internal ||
          Function.Link == semir::Linkage::Private)
        continue;
      std::string Name = Interface.Names.get(Function.Name).str();
      if (Opts.Demangle)
        Name = demangle(Name);
      llvm::outs() << (Function.IsDeclaration ? "declare function "
                                              : "function ")
                   << Name << "\n";
    }
    for (const semir::Global &Global : Interface.Globals) {
      if (Global.IsImported || Global.Link == semir::Linkage::Internal ||
          Global.Link == semir::Linkage::Private)
        continue;
      std::string Name = Interface.Names.get(Global.Name).str();
      if (Opts.Demangle)
        Name = demangle(Name);
      llvm::outs() << (Global.IsDeclaration ? "declare global " : "global ")
                   << Name << "\n";
    }
    return 0;
  }
  if (!Compiler.checkDuplicateExternalSymbols()) {
    Diagnostics.print(llvm::errs());
    return 1;
  }

  std::string HeaderPath = Opts.EmitHeaderPath;
  if (HeaderPath.empty() && Opts.EmitHeaderDir.empty() &&
      Opts.EmitHeaderPath.empty() && Opts.EmitObj && !Opts.NoEmitHeader &&
      (MainUnit->Interface->CHeaderName.size() != 0 ||
       MainUnit->Interface->HasCExports)) {
    if (!MainUnit->Interface->CHeaderName.empty()) {
      llvm::SmallString<256> Path(Output);
      llvm::sys::path::remove_filename(Path);
      llvm::sys::path::append(Path, MainUnit->Interface->CHeaderName);
      HeaderPath = Path.str().str();
    } else {
      llvm::StringRef ModuleName =
          llvm::StringRef(ModulePath).rsplit('.').second;
      if (ModuleName.empty())
        ModuleName = ModulePath;
      llvm::SmallString<256> Path(ModuleName);
      llvm::sys::path::replace_extension(Path, "h");
      llvm::SmallString<256> OutputDir(Output);
      llvm::sys::path::remove_filename(OutputDir);
      llvm::sys::path::append(OutputDir, Path);
      HeaderPath = OutputDir.str().str();
    }
  }
  if (HeaderPath.empty() && !Opts.EmitHeaderDir.empty()) {
    std::string HeaderName = MainUnit->Interface->CHeaderName;
    if (HeaderName.empty()) {
      llvm::StringRef ModuleName =
          llvm::StringRef(ModulePath).rsplit('.').second;
      if (ModuleName.empty())
        ModuleName = ModulePath;
      HeaderName = ModuleName.str() + ".h";
    }
    llvm::SmallString<256> Path(Opts.EmitHeaderDir);
    llvm::sys::fs::create_directories(Path);
    llvm::sys::path::append(Path, HeaderName);
    HeaderPath = Path.str().str();
  }
  if (!HeaderPath.empty()) {
    std::string HeaderName = llvm::sys::path::filename(HeaderPath).str();
    if (!MainUnit->Interface->CHeaderName.empty())
      HeaderName = MainUnit->Interface->CHeaderName;
    // Generate the header before opening the destination so a rejected
    // declaration does not leave an empty file behind.
    std::string HeaderContents;
    llvm::raw_string_ostream HeaderBuffer(HeaderContents);
    llvm::Error Error =
        writeCHeader(*MainUnit->Interface, HeaderBuffer, HeaderName);
    if (Error) {
      llvm::errs() << "pllvm: " << llvm::toString(std::move(Error)) << '\n';
      return 1;
    }
    HeaderBuffer.flush();
    std::error_code Ec;
    llvm::raw_fd_ostream HeaderStream(HeaderPath, Ec, llvm::sys::fs::OF_None);
    if (Ec) {
      llvm::errs() << "pllvm: cannot write header '" << HeaderPath << "'\n";
      return 1;
    }
    HeaderStream << HeaderContents;
  }

  if (!Opts.EmitInterfacePath.empty()) {
    std::error_code Ec;
    llvm::raw_fd_ostream InterfaceStream(Opts.EmitInterfacePath, Ec,
                                         llvm::sys::fs::OF_None);
    if (Ec) {
      llvm::errs() << "pllvm: cannot write interface '"
                   << Opts.EmitInterfacePath << "'\n";
      return 1;
    }
    std::string InterfaceTarget = Opts.Target;
    if (InterfaceTarget.empty())
      InterfaceTarget = llvm::sys::getDefaultTargetTriple();
    semir::writeInterface(*MainUnit->Interface, ModulePath, InterfaceTarget,
                          InterfaceDataLayout,
                          MainUnit->Interface->Configuration, InterfaceStream);
  }

  if (Opts.Check)
    return 0;

  llvm::SmallVector<std::string, 0> Objects;
  llvm::SmallVector<std::string, 0> TemporaryObjects;
  if (!Link) {
    if (llvm::Error Error = codegen::writeModule(*MainUnit->LLVM, Output,
                                                 makeEmissionSettings(Opts))) {
      llvm::errs() << "pllvm: " << llvm::toString(std::move(Error)) << '\n';
      return 1;
    }
    return 0;
  }

  // Executable: emit one object per module and let clang link them.
  bool Lto = !Opts.LTO.empty() && Opts.LTO != "false" && Opts.LTO != "none";
  unsigned CodegenUnits = 1;
  if (!Opts.CodegenUnits.empty())
    llvm::StringRef(Opts.CodegenUnits).getAsInteger(10, CodegenUnits);
  if (CodegenUnits == 0)
    CodegenUnits = 1;
  if (Lto || Opts.SplitDwarf)
    CodegenUnits = 1;

  // Link-style builds compile each module separately, so clang would name each
  // record after a temporary object. Collect the per-module records and merge
  // them into the record file the user asked for.
  bool SaveRecord = Opts.SaveOptimizationRecord && !Lto;
  llvm::remarks::Format RecordFormat = llvm::remarks::Format::YAML;
  if (SaveRecord) {
    auto FormatOrErr = parseRemarkFormat(Opts);
    if (!FormatOrErr) {
      llvm::errs() << "pllvm: " << llvm::toString(FormatOrErr.takeError())
                   << '\n';
      return 1;
    }
    RecordFormat = *FormatOrErr;
  }
  std::string RecordPath;
  if (SaveRecord)
    RecordPath = Opts.OptimizationRecordFile.empty()
                     ? defaultRecordPath(Output, RecordFormat)
                     : Opts.OptimizationRecordFile;
  llvm::SmallVector<std::string, 0> RecordPaths;

  // Every unit emits with the same options; only the split-DWARF output and
  // the optimization record are per-unit.
  codegen::EmissionSettings UnitSettings = makeEmissionSettings(Opts);
  applyOutputKind(UnitSettings, Opts,
                  Lto ? codegen::OutputKind::Bitcode
                      : codegen::OutputKind::Object);
  for (auto &UnitPtr : Compiler.getUnits()) {
    ModuleUnit &Unit = *UnitPtr;
    if (!Unit.ObjectPath.empty()) {
      Objects.push_back(Unit.ObjectPath);
      continue;
    }
    if (!Unit.LLVM)
      continue;
    auto WritePartition = [&](llvm::Module &Partition) -> llvm::Error {
      llvm::SmallString<128> ObjectPath;
      if (std::error_code Error = llvm::sys::fs::createTemporaryFile(
              "pllvm", Lto ? "bc" : "o", ObjectPath))
        return llvm::createStringError(Error,
                                       "cannot create temporary output file");
      codegen::EmissionSettings Settings = UnitSettings;
      if (Settings.SplitDwarf) {
        llvm::SmallString<256> DwoPath(Output);
        llvm::sys::path::remove_filename(DwoPath);
        llvm::sys::path::append(DwoPath, Unit.SplitDwarfName);
        Settings.SplitDwarfOutput = DwoPath.str().str();
      }
      if (SaveRecord) {
        llvm::SmallString<128> RecordTemp;
        if (std::error_code Error = llvm::sys::fs::createTemporaryFile(
                "pllvm-remark",
                RecordFormat == llvm::remarks::Format::Bitstream ? "bitstream"
                                                                 : "yaml",
                RecordTemp))
          return llvm::createStringError(
              Error, "cannot create temporary optimization record");
        Settings.OptimizationRecordFile = RecordTemp.str().str();
      }
      if (llvm::Error Error =
              codegen::writeModule(Partition, ObjectPath, Settings)) {
        if (SaveRecord)
          llvm::sys::fs::remove(Settings.OptimizationRecordFile);
        return Error;
      }
      if (SaveRecord)
        RecordPaths.push_back(Settings.OptimizationRecordFile);
      Objects.push_back(ObjectPath.str().str());
      TemporaryObjects.push_back(ObjectPath.str().str());
      return llvm::Error::success();
    };
    if (llvm::Error Error = codegen::emitCodeGenUnits(*Unit.LLVM, CodegenUnits,
                                                      WritePartition)) {
      llvm::errs() << "pllvm: " << llvm::toString(std::move(Error)) << '\n';
      return 1;
    }
  }
  auto RemoveTemporaryObjects = [&]() {
    for (const std::string &Object : TemporaryObjects)
      llvm::sys::fs::remove(Object);
  };

  llvm::Error RecordError = llvm::Error::success();
  if (SaveRecord) {
    llvm::remarks::RemarkLinker Linker;
    for (const std::string &Path : RecordPaths) {
      auto BufferOrErr = llvm::MemoryBuffer::getFile(Path);
      if (!BufferOrErr) {
        RecordError = llvm::createStringError(
            BufferOrErr.getError(), "cannot read optimization record '%s'",
            Path.c_str());
        break;
      }
      llvm::StringRef Buffer = (*BufferOrErr)->getBuffer();
      if (Buffer.empty())
        continue;
      if (llvm::Error Error = Linker.link(Buffer)) {
        RecordError = std::move(Error);
        break;
      }
    }
    if (!RecordError) {
      std::error_code Error;
      llvm::raw_fd_ostream Stream(RecordPath, Error, llvm::sys::fs::OF_None);
      if (Error)
        RecordError = llvm::createStringError(
            Error, "cannot write optimization record '%s'", RecordPath.c_str());
      else
        RecordError = Linker.serialize(Stream, RecordFormat);
    }
    for (const std::string &Path : RecordPaths)
      llvm::sys::fs::remove(Path);
  }
  if (RecordError) {
    RemoveTemporaryObjects();
    llvm::errs() << "pllvm: " << llvm::toString(std::move(RecordError)) << '\n';
    return 1;
  }

  llvm::Error LinkError =
      codegen::linkExecutable(Objects, Output, makeLinkSettings(Opts));
  RemoveTemporaryObjects();
  if (LinkError) {
    llvm::errs() << "pllvm: " << llvm::toString(std::move(LinkError)) << '\n';
    return 1;
  }
  return 0;
}

static int runPgoCommand(const Options &Opts) {
  auto Profdata = llvm::sys::findProgramByName("llvm-profdata");
  if (!Profdata) {
    llvm::errs() << "pllvm: llvm-profdata not found\n";
    return 1;
  }
  llvm::StringRef Command;
  if (Opts.Pgo == "merge")
    Command = "merge";
  else if (Opts.Pgo == "show")
    Command = "show";
  else
    llvm_unreachable("pgo command validated by the option parser");
  llvm::SmallVector<llvm::StringRef, 8> Arguments;
  Arguments.push_back("llvm-profdata");
  Arguments.push_back(Command);
  if (!Opts.Output.empty() && Opts.Pgo == "merge") {
    Arguments.push_back("-o");
    Arguments.push_back(Opts.Output);
  }
  for (const std::string &Input : Opts.Inputs)
    Arguments.push_back(Input);
  std::string Error;
  int Result = llvm::sys::ExecuteAndWait(*Profdata, Arguments, std::nullopt, {},
                                         0, 0, &Error);
  if (Result != 0 && !Error.empty())
    llvm::errs() << "pllvm: " << Error << '\n';
  return Result;
}

int run(const Options &Opts) {
  if (!Opts.Pgo.empty())
    return runPgoCommand(Opts);
  if (Opts.Inputs.empty()) {
    llvm::errs() << "pllvm: no input files\n";
    return 1;
  }
  if (Opts.Inputs.size() != 1) {
    llvm::errs()
        << "pllvm: exactly one input file is supported per invocation\n";
    return 1;
  }
  return compileProgram(Opts, Opts.Inputs[0]);
}

} // namespace pllvm::driver
