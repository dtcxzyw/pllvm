// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Driver.h"

#include "pllvm/CodeGen/CImport.h"
#include "pllvm/CodeGen/CodeGen.h"
#include "pllvm/CodeGen/ExportHeader.h"
#include "pllvm/Driver/LibcPackage.h"
#include "pllvm/IR/IR.h"
#include "pllvm/Meta/MetaPackage.h"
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
#include <string>
#include <utility>
#include <vector>

namespace pllvm::driver {

namespace {

std::string defaultOutputPath(llvm::StringRef input, const Options &options) {
  if (!options.Output.empty())
    return options.Output;
  llvm::SmallString<128> path(input);
  llvm::sys::path::replace_extension(path, "");
  if (options.EmitLLVM)
    return (path + ".bc").str();
  if (options.EmitLLVMText)
    return (path + ".ll").str();
  if (options.EmitAsm)
    return (path + ".s").str();
  if (options.EmitObj || options.Compile)
    return (path + ".o").str();
  return "a.out";
}

void collectImportCHeaders(const ParsedFile &parsed,
                           llvm::SmallVectorImpl<std::string> &headers) {
  for (NodeId item : parsed.Items) {
    if (parsed.Tree.getNodeKind(item) != NodeKind::MetaImportC)
      continue;
    TokenIndex start = parsed.Tree.getTokenIndex(item);
    TokenIndex end = parsed.Tree.getEndTokenIndex(item);
    bool sawHeader = false;
    for (TokenIndex index = start;
         index.getRawEncoding() <= end.getRawEncoding();
         index = TokenIndex(index.getRawEncoding() + 1)) {
      const Token &token = parsed.Tokens.getToken(index);
      if (token.Kind == TokenKind::Identifier &&
          parsed.Tokens.getSpelling(index) == "as")
        break;
      if (token.Kind != TokenKind::String)
        continue;
      llvm::StringRef spelling = parsed.Tokens.getSpelling(index);
      if (spelling.size() >= 2 && spelling.front() == '"' &&
          spelling.back() == '"')
        spelling = spelling.slice(1, spelling.size() - 1);
      headers.push_back(spelling.str());
      sawHeader = true;
    }
    if (!sawHeader)
      continue;
  }
}

codegen::TargetSettings makeTargetSettings(const Options &options) {
  codegen::TargetSettings settings;
  settings.Triple = options.Target;
  settings.CPU = options.TargetCPU;
  settings.Features = options.TargetFeatures;
  settings.TuneCPU = options.TuneCPU;
  settings.DebugCompression = options.DebugCompression;
  return settings;
}

codegen::EmissionSettings makeEmissionSettings(const Options &options) {
  codegen::EmissionSettings settings;
  settings.Target = makeTargetSettings(options);
  if (options.EmitLLVM)
    settings.Kind = codegen::OutputKind::Bitcode;
  else if (options.EmitLLVMText)
    settings.Kind = codegen::OutputKind::LLVMText;
  else if (options.EmitAsm)
    settings.Kind = codegen::OutputKind::Assembly;
  else
    settings.Kind = codegen::OutputKind::Object;
  settings.OptLevel = codegen::parseOptimizationLevel(options.OptLevel);
  settings.UseClangDriver = true;
  settings.StripDebugInfo = !options.Strip.empty() &&
                            options.Strip != "false" && options.Strip != "none";
  settings.SplitDwarf =
      options.SplitDwarf && settings.Kind == codegen::OutputKind::Object;
  if (options.SplitDwarfKind == "packed")
    settings.SplitDwarf = false;
  settings.DebugInfo = options.DebugInfo;
  settings.PgoGenerate = options.PgoGenerate;
  settings.PgoContextSensitive = options.PgoContextSensitive;
  settings.PgoUse = options.PgoUse;
  settings.PgoSample = options.PgoSample;
  settings.DwarfVersion = options.DwarfVersion;
  settings.DebugLineTablesOnly = options.DebugLineTablesOnly;
  settings.DebugCodeView = options.DebugCodeView;
  settings.Sanitizers.assign(options.Sanitizers.begin(),
                             options.Sanitizers.end());
  return settings;
}

std::string expandTargetFeatures(llvm::StringRef tripleName,
                                 llvm::StringRef cpu,
                                 llvm::StringRef features) {
  llvm::SmallVector<llvm::StringRef, 8> parts;
  features.split(parts, ',');
  std::vector<std::string> explicitFeatures;
  std::vector<std::string> featureVector;
  for (llvm::StringRef part : parts) {
    part = part.trim();
    if (part.empty())
      continue;
    std::string text = part.str();
    explicitFeatures.push_back(text);
    featureVector.push_back(text);
  }
  clang::DiagnosticOptions diagnosticOptions;
  clang::DiagnosticsEngine diagnostics(new clang::DiagnosticIDs(),
                                       diagnosticOptions,
                                       new clang::IgnoringDiagConsumer());
  clang::TargetOptions targetOptions;
  targetOptions.Triple = tripleName.str();
  targetOptions.CPU = cpu.str();
  targetOptions.Features = featureVector;
  std::unique_ptr<clang::TargetInfo> target(
      clang::TargetInfo::CreateTargetInfo(diagnostics, targetOptions));
  if (!target)
    return features.str();
  llvm::StringMap<bool> featureMap;
  target->initFeatureMap(featureMap, diagnostics, cpu, featureVector);
  std::string expanded;
  for (const auto &entry : featureMap) {
    if (!entry.second)
      continue;
    if (!expanded.empty())
      expanded += ",";
    expanded += "+";
    expanded += entry.first().str();
  }
  for (const std::string &feature : explicitFeatures) {
    llvm::SmallVector<llvm::StringRef, 32> expandedParts;
    llvm::StringRef(expanded).split(expandedParts, ',');
    bool present = false;
    for (llvm::StringRef candidate : expandedParts)
      if (candidate == feature) {
        present = true;
        break;
      }
    if (!present) {
      if (!expanded.empty())
        expanded += ",";
      expanded += feature;
    }
  }
  return expanded;
}

codegen::LinkSettings makeLinkSettings(const Options &options) {
  codegen::LinkSettings settings;
  settings.Triple = options.Target;
  if (!options.LTO.empty() && options.LTO != "false" && options.LTO != "none")
    settings.LTO = options.LTO;
  if (!options.Strip.empty() && options.Strip != "false" &&
      options.Strip != "none")
    settings.Strip =
        options.Strip == "all" || options.Strip == "true" ? "all" : "debug";
  settings.PgoGenerate = options.PgoGenerate;
  settings.PgoContextSensitive = options.PgoContextSensitive;
  settings.Verbose = options.Verbose;
  settings.ExtraObjects = options.LinkObjects;
  settings.Libraries = options.LinkLibraries;
  settings.SearchPaths = options.LinkSearchPaths;
  settings.Freestanding = options.Freestanding;
  return settings;
}

bool isModuleSegment(llvm::StringRef segment) {
  if (segment.empty())
    return false;
  for (char c : segment) {
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_' || c == '-'))
      return false;
  }
  return true;
}

bool validateModulePath(llvm::StringRef path, std::string &error) {
  if (path.empty()) {
    error = "module path is empty";
    return false;
  }
  size_t start = 0;
  while (start <= path.size()) {
    size_t end = path.find('.', start);
    if (end == llvm::StringRef::npos)
      end = path.size();
    llvm::StringRef segment = path.slice(start, end);
    if (!isModuleSegment(segment)) {
      error = segment.empty() ? "empty path segment"
                              : "invalid path segment '" + segment.str() + "'";
      return false;
    }
    if (end == path.size())
      break;
    start = end + 1;
  }
  return true;
}

bool isRootFileStem(llvm::StringRef stem) {
  return stem == "lib" || stem == "root" || stem == "main";
}

struct ImportSpec {
  SourceLocation Location;
  SourceRange Range;
  std::string Path;
  std::string Alias;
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
};

class ModuleCompiler {
public:
  ModuleCompiler(const Options &options, SourceManager &sourceManager,
                 DiagnosticEngine &diagnostics, std::string dataLayout,
                 std::string outputPath, bool linkMode)
      : OptionsRef(options), SourceManagerRef(sourceManager),
        Diagnostics(diagnostics), DataLayout(std::move(dataLayout)),
        OutputPath(std::move(outputPath)), LinkMode(linkMode) {}

  ModuleUnit *compile(llvm::StringRef path, llvm::StringRef modulePath,
                      bool allowCache, bool interfaceOnly = false);
  std::string cacheConfiguration() const;
  llvm::SmallString<256> cachePath(llvm::StringRef canonical,
                                   llvm::StringRef modulePath,
                                   llvm::StringRef suffix,
                                   uint64_t sourceHash) const;
  static uint64_t sourceHash(llvm::StringRef path);
  llvm::ArrayRef<std::unique_ptr<ModuleUnit>> getUnits() const { return Units; }
  bool checkDuplicateExternalSymbols();

private:
  std::string canonicalPath(llvm::StringRef path) const;
  std::string resolveImport(llvm::StringRef importer,
                            llvm::StringRef modulePath,
                            llvm::StringRef localPath) const;
  llvm::SmallVector<ImportSpec, 0> collectImports(ParsedFile &parsed,
                                                  bool warnPlacement) const;
  void ensureMetaInterface();
  bool isMappedPackage(llvm::StringRef name) const;
  std::string packageNameFor(llvm::StringRef modulePath,
                             llvm::StringRef canonical) const;

  const Options &OptionsRef;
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
  bool MetaInterfaceReady = false;
};

std::string ModuleCompiler::canonicalPath(llvm::StringRef path) const {
  llvm::SmallString<256> resolved;
  if (!llvm::sys::fs::real_path(path, resolved))
    return resolved.str().str();
  return path.str();
}

llvm::SmallVector<ImportSpec, 0>
ModuleCompiler::collectImports(ParsedFile &parsed, bool warnPlacement) const {
  llvm::SmallVector<ImportSpec, 0> imports;
  bool sawNonImport = false;
  for (NodeId item : parsed.Items) {
    NodeKind itemKind = parsed.Tree.getNodeKind(item);
    if (itemKind != NodeKind::MetaImport && itemKind != NodeKind::MetaImportC) {
      sawNonImport = true;
      continue;
    }
    if ((itemKind == NodeKind::MetaImport ||
         itemKind == NodeKind::MetaImportC) &&
        sawNonImport && warnPlacement)
      Diagnostics.report(DiagnosticID::warn_import_placement,
                         parsed.Tree.getLocation(parsed.Tokens, item));
    if (itemKind != NodeKind::MetaImport)
      continue;
    TokenIndex start = parsed.Tree.getTokenIndex(item);
    TokenIndex end = parsed.Tree.getEndTokenIndex(item);
    ImportSpec spec;
    spec.Location = parsed.Tokens.getLocation(start);
    auto tokenEnd = [&](TokenIndex index) {
      SourceLocation location = parsed.Tokens.getLocation(index);
      return SourceLocation(location.getFile(),
                            location.getOffset() +
                                parsed.Tokens.getSpelling(index).size());
    };
    spec.Range = SourceRange(spec.Location, tokenEnd(end));
    uint32_t i = start.getRawEncoding();
    while (i <= end.getRawEncoding() &&
           parsed.Tokens.getToken(TokenIndex(i)).Kind != TokenKind::Identifier)
      ++i;
    if (i > end.getRawEncoding() ||
        parsed.Tokens.getSpelling(TokenIndex(i)) == "import")
      ++i;
    if (i <= end.getRawEncoding() &&
        parsed.Tokens.getToken(TokenIndex(i)).Kind == TokenKind::Identifier)
      spec.Path = parsed.Tokens.getSpelling(TokenIndex(i)).str();
    if (spec.Path.empty())
      continue;
    ++i;
    if (i <= end.getRawEncoding() &&
        parsed.Tokens.getToken(TokenIndex(i)).Kind == TokenKind::Identifier &&
        parsed.Tokens.getSpelling(TokenIndex(i)) == "as") {
      ++i;
      if (i <= end.getRawEncoding())
        spec.Alias = parsed.Tokens.getSpelling(TokenIndex(i)).str();
      ++i;
    }
    if (i <= end.getRawEncoding() &&
        parsed.Tokens.getToken(TokenIndex(i)).Kind == TokenKind::DoubleColon) {
      ++i;
      if (i <= end.getRawEncoding() &&
          parsed.Tokens.getToken(TokenIndex(i)).Kind == TokenKind::Star) {
        spec.Glob = true;
      } else if (i <= end.getRawEncoding() &&
                 parsed.Tokens.getToken(TokenIndex(i)).Kind ==
                     TokenKind::LBrace) {
        ++i;
        while (i <= end.getRawEncoding() &&
               parsed.Tokens.getToken(TokenIndex(i)).Kind !=
                   TokenKind::RBrace) {
          if (parsed.Tokens.getToken(TokenIndex(i)).Kind ==
              TokenKind::Identifier) {
            TokenIndex nameStart(i);
            std::string name = parsed.Tokens.getSpelling(nameStart).str();
            std::string alias;
            ++i;
            if (i <= end.getRawEncoding() &&
                parsed.Tokens.getToken(TokenIndex(i)).Kind ==
                    TokenKind::Identifier &&
                parsed.Tokens.getSpelling(TokenIndex(i)) == "as") {
              ++i;
              if (i <= end.getRawEncoding()) {
                alias = parsed.Tokens.getSpelling(TokenIndex(i)).str();
                ++i;
              }
            }
            TokenIndex nameEnd(i - 1);
            SourceRange range(parsed.Tokens.getLocation(nameStart),
                              tokenEnd(nameEnd));
            if (i <= end.getRawEncoding() &&
                parsed.Tokens.getToken(TokenIndex(i)).Kind ==
                    TokenKind::Comma) {
              range = SourceRange(parsed.Tokens.getLocation(nameStart),
                                  tokenEnd(TokenIndex(i)));
            } else {
              uint32_t before = nameStart.getRawEncoding();
              while (before > 0 &&
                     parsed.Tokens.getToken(TokenIndex(before - 1)).Kind !=
                         TokenKind::LBrace) {
                if (parsed.Tokens.getToken(TokenIndex(before - 1)).Kind ==
                    TokenKind::Comma) {
                  range = SourceRange(
                      parsed.Tokens.getLocation(TokenIndex(before - 1)),
                      range.getEnd());
                  break;
                }
                --before;
              }
            }
            spec.Selected.emplace_back(name, alias);
            spec.SelectedRanges.push_back(range);
            continue;
          }
          ++i;
        }
      }
    }
    imports.push_back(std::move(spec));
  }
  return imports;
}

bool ModuleCompiler::isMappedPackage(llvm::StringRef name) const {
  for (const std::string &mapping : OptionsRef.Packages) {
    size_t equals = mapping.find('=');
    if (equals == std::string::npos)
      continue;
    if (llvm::StringRef(mapping).take_front(equals) == name)
      return true;
  }
  return false;
}

std::string ModuleCompiler::packageNameFor(llvm::StringRef modulePath,
                                           llvm::StringRef canonical) const {
  if (modulePath.contains('.'))
    return modulePath.split('.').first.str();
  if (!OptionsRef.ModulePath.empty() && OptionsRef.ModulePath == modulePath)
    return modulePath.str();
  for (const std::string &mapping : OptionsRef.Packages) {
    size_t equals = mapping.find('=');
    if (equals == std::string::npos)
      continue;
    llvm::StringRef name = llvm::StringRef(mapping).take_front(equals);
    if (name != modulePath)
      continue;
    llvm::StringRef root = llvm::StringRef(mapping).drop_front(equals + 1);
    llvm::SmallString<256> resolved;
    if (llvm::sys::fs::real_path(root, resolved))
      continue;
    std::string rootPath = resolved.str().str();
    if (!rootPath.empty() && rootPath.back() == '/')
      rootPath.pop_back();
    if (canonical == rootPath)
      return modulePath.str();
    if (canonical.starts_with(rootPath) && canonical.size() > rootPath.size() &&
        (canonical[rootPath.size()] == '/' ||
         canonical[rootPath.size()] == '\\'))
      return modulePath.str();
  }
  return {};
}

std::string ModuleCompiler::resolveImport(llvm::StringRef importer,
                                          llvm::StringRef modulePath,
                                          llvm::StringRef localPath) const {
  auto tryCandidate = [&](llvm::SmallString<256> candidate) -> std::string {
    if (llvm::sys::fs::exists(candidate))
      return candidate.str().str();
    return {};
  };

  llvm::SmallString<256> importerDir(importer);
  llvm::sys::path::remove_filename(importerDir);
  llvm::StringRef last = localPath.rsplit('.').second;
  if (last.empty())
    last = localPath;
  llvm::SmallString<128> relative(localPath);
  for (char &c : relative)
    if (c == '.')
      c = '/';

  // Package mappings.
  std::string packageName = modulePath.split('.').first.str();
  for (const std::string &mapping : OptionsRef.Packages) {
    size_t equals = mapping.find('=');
    if (equals == std::string::npos)
      continue;
    llvm::StringRef name = llvm::StringRef(mapping).take_front(equals);
    llvm::StringRef root = llvm::StringRef(mapping).drop_front(equals + 1);
    if (name != packageName)
      continue;
    llvm::SmallVector<llvm::SmallString<256>, 6> candidates;
    if (!modulePath.contains('.') && llvm::StringRef(root).ends_with(".plli"))
      return root.str();
    llvm::SmallString<256> candidate(root);
    llvm::sys::path::append(candidate, "src");
    llvm::sys::path::append(candidate, relative);
    llvm::sys::path::replace_extension(candidate, ".pll");
    candidates.push_back(candidate);
    candidate = root;
    llvm::sys::path::append(candidate, relative);
    llvm::sys::path::replace_extension(candidate, ".pll");
    candidates.push_back(candidate);
    if (!modulePath.contains('.')) {
      candidate = root;
      llvm::sys::path::append(candidate, "src");
      llvm::sys::path::append(candidate, "lib.pll");
      candidates.push_back(candidate);
      candidate = root;
      llvm::sys::path::append(candidate, "src");
      llvm::sys::path::append(candidate, "root.pll");
      candidates.push_back(candidate);
      candidate = root;
      llvm::sys::path::append(candidate, "lib.plli");
      candidates.push_back(candidate);
    }
    candidate = root;
    llvm::sys::path::append(candidate, "src");
    llvm::sys::path::append(candidate, relative);
    llvm::sys::path::replace_extension(candidate, ".plli");
    candidates.push_back(candidate);
    for (const auto &path : candidates)
      if (std::string result = tryCandidate(path); !result.empty())
        return result;
  }

  // Search paths.
  llvm::SmallVector<llvm::StringRef, 8> searchPaths;
  for (const std::string &path : OptionsRef.SearchPaths)
    searchPaths.push_back(path);
  for (const std::string &path : OptionsRef.SystemSearchPaths)
    searchPaths.push_back(path);
  for (llvm::StringRef directory : searchPaths) {
    llvm::SmallString<256> candidate(directory);
    llvm::sys::path::append(candidate, relative);
    llvm::sys::path::replace_extension(candidate, ".pll");
    if (std::string result = tryCandidate(candidate); !result.empty())
      return result;
    candidate = directory;
    llvm::sys::path::append(candidate, last);
    llvm::sys::path::replace_extension(candidate, ".pll");
    if (std::string result = tryCandidate(candidate); !result.empty())
      return result;
    candidate = directory;
    llvm::sys::path::append(candidate, last);
    llvm::sys::path::replace_extension(candidate, ".plli");
    if (std::string result = tryCandidate(candidate); !result.empty())
      return result;
    if (!modulePath.contains('.')) {
      candidate = directory;
      llvm::sys::path::append(candidate, "lib.pll");
      if (std::string result = tryCandidate(candidate); !result.empty())
        return result;
      candidate = directory;
      llvm::sys::path::append(candidate, "lib.plli");
      if (std::string result = tryCandidate(candidate); !result.empty())
        return result;
    }
  }

  // Relative to the importer.
  llvm::SmallString<256> candidate(importerDir);
  llvm::sys::path::append(candidate, last);
  llvm::sys::path::replace_extension(candidate, ".pll");
  if (std::string result = tryCandidate(candidate); !result.empty())
    return result;
  candidate = importerDir;
  llvm::sys::path::append(candidate, relative);
  llvm::sys::path::replace_extension(candidate, ".pll");
  return tryCandidate(candidate);
}

uint64_t ModuleCompiler::sourceHash(llvm::StringRef path) {
  auto bufferOrErr = llvm::MemoryBuffer::getFile(path);
  if (!bufferOrErr)
    return 0;
  uint64_t hash = 1469598103934665603ull;
  for (char c : (*bufferOrErr)->getBuffer()) {
    hash ^= static_cast<unsigned char>(c);
    hash *= 1099511628211ull;
  }
  return hash;
}

llvm::SmallString<256>
ModuleCompiler::cachePath(llvm::StringRef canonical, llvm::StringRef modulePath,
                          llvm::StringRef suffix,
                          uint64_t sourceHashValue) const {
  llvm::SmallString<256> result(OptionsRef.CacheDir);
  if (result.empty())
    return result;
  llvm::SmallString<256> encoded(canonical);
  for (char &c : encoded) {
    if (c == '/' || c == '\\')
      c = '_';
  }
  llvm::sys::path::append(result, encoded);
  result += "." + llvm::Twine(sourceHashValue).str();
  llvm::StringRef target = OptionsRef.Target;
  std::string targetText =
      target.empty() ? llvm::sys::getDefaultTargetTriple() : target.str();
  uint64_t configurationHash = llvm::hash_value(
      (cacheConfiguration() + "|" + modulePath.str() + "|" + targetText + "|" +
       DataLayout + "|" + std::string(pllvm::version())));
  result += "." + llvm::utohexstr(configurationHash);
  result += suffix;
  return result;
}

std::string ModuleCompiler::cacheConfiguration() const {
  std::string configuration;
  for (const std::string &cfg : OptionsRef.CFG) {
    if (!configuration.empty())
      configuration += ",";
    configuration += cfg;
  }
  if (OptionsRef.PgoGenerate)
    configuration += ";pgo=generate";
  if (!OptionsRef.PgoUse.empty())
    configuration +=
        ";pgo-use=" + llvm::utohexstr(sourceHash(OptionsRef.PgoUse));
  if (!OptionsRef.PgoSample.empty())
    configuration +=
        ";pgo-sample=" + llvm::utohexstr(sourceHash(OptionsRef.PgoSample));
  if (OptionsRef.PgoContextSensitive)
    configuration += ";pgo-cs";
  configuration += ";target-cpu=" + OptionsRef.TargetCPU;
  configuration += ";target-features=" + OptionsRef.TargetFeatures;
  configuration += ";tune-cpu=" + OptionsRef.TuneCPU;
  if (OptionsRef.DebugInfo)
    configuration += ";debug";
  if (OptionsRef.DebugLineTablesOnly)
    configuration += ";line-tables";
  if (OptionsRef.DebugPubnames)
    configuration += ";pubnames";
  if (OptionsRef.DebugCodeView)
    configuration += ";codeview";
  if (OptionsRef.SplitDwarf)
    configuration += ";split-dwarf";
  if (!OptionsRef.SplitDwarfKind.empty())
    configuration += ";split-debuginfo=" + OptionsRef.SplitDwarfKind;
  if (!OptionsRef.DebugCompression.empty())
    configuration += ";debug-compression=" + OptionsRef.DebugCompression;
  if (!OptionsRef.DwarfVersion.empty())
    configuration += ";dwarf-version=" + OptionsRef.DwarfVersion;
  if (OptionsRef.DefaultNounwind)
    configuration += ";default-nounwind";
  if (OptionsRef.DefaultNoundef)
    configuration += ";default-noundef";
  if (!OptionsRef.DefaultFastMath.empty())
    configuration += ";default-fast-math=" + OptionsRef.DefaultFastMath;
  if (!OptionsRef.OptLevel.empty())
    configuration += ";opt=" + OptionsRef.OptLevel;
  if (!OptionsRef.CodegenUnits.empty())
    configuration += ";codegen-units=" + OptionsRef.CodegenUnits;
  if (OptionsRef.Freestanding)
    configuration += ";freestanding";
  for (const std::string &sanitizer : OptionsRef.Sanitizers)
    configuration += ";sanitize=" + sanitizer;
  if (!OptionsRef.PathRemaps.empty()) {
    std::string remaps;
    for (const std::string &remap : OptionsRef.PathRemaps) {
      if (!remaps.empty())
        remaps += "\0";
      remaps += remap;
    }
    configuration +=
        ";path-remaps=" + llvm::utohexstr(llvm::hash_value(remaps));
  }
  if (!OptionsRef.DebugCompilationDir.empty())
    configuration +=
        ";debug-compilation-dir=" +
        llvm::utohexstr(llvm::hash_value(OptionsRef.DebugCompilationDir));
  return configuration;
}

void ModuleCompiler::ensureMetaInterface() {
  if (MetaInterfaceReady)
    return;
  MetaInterfaceReady = true;

  std::string target = OptionsRef.Target;
  if (target.empty())
    target = llvm::sys::getDefaultTargetTriple();
  std::string text = meta::generateMetaInterface(pllvm::version(), target,
                                                 cacheConfiguration());
  if (OptionsRef.CacheDir.empty())
    return;

  llvm::sys::fs::create_directories(OptionsRef.CacheDir);
  llvm::SmallString<256> path(OptionsRef.CacheDir);
  llvm::sys::path::append(path, "pllvm.meta.interface");
  if (llvm::sys::fs::exists(path)) {
    auto bufferOrErr = llvm::MemoryBuffer::getFile(path);
    if (bufferOrErr) {
      std::string error;
      if (meta::validateMetaInterface((*bufferOrErr)->getBuffer(),
                                      pllvm::version(), target,
                                      cacheConfiguration(), error)) {
        if (OptionsRef.Verbose)
          llvm::errs() << "pllvm: meta interface cache hit\n";
        return;
      }
      if (OptionsRef.Verbose)
        llvm::errs() << "pllvm: meta interface cache miss: " << error << "\n";
    }
  }

  std::error_code ec;
  llvm::raw_fd_ostream stream(path, ec, llvm::sys::fs::OF_None);
  if (ec) {
    if (OptionsRef.Verbose)
      llvm::errs() << "pllvm: cannot write meta interface cache: "
                   << ec.message() << "\n";
    return;
  }
  stream << text;
  if (OptionsRef.Verbose)
    llvm::errs() << "pllvm: meta interface cache miss for " << path << "\n";
}

bool ModuleCompiler::checkDuplicateExternalSymbols() {
  llvm::StringMap<llvm::StringRef> definitions;
  auto check = [&](llvm::StringRef name, semir::Linkage linkage,
                   bool isDeclaration, llvm::StringRef module) {
    if (name.empty() || isDeclaration || linkage != semir::Linkage::External)
      return true;
    auto [it, inserted] = definitions.try_emplace(name, module);
    if (inserted)
      return true;
    Diagnostics.report(DiagnosticID::err_duplicate_symbol, SourceLocation(),
                       {demangle(name), it->second.str(), module.str()});
    return false;
  };
  for (const auto &unitPtr : Units) {
    if (!unitPtr->Interface)
      continue;
    const semir::Module &module = *unitPtr->Interface;
    for (const semir::Function &function : module.Functions)
      if (!check(module.Names.get(function.Name), function.Link,
                 function.IsDeclaration, unitPtr->ModulePath))
        return false;
    for (const semir::Global &global : module.Globals)
      if (!check(module.Names.get(global.Name), global.Link,
                 global.IsDeclaration, unitPtr->ModulePath))
        return false;
    for (const semir::Alias &alias : module.Aliases)
      if (!check(module.Names.get(alias.Name), alias.Link, false,
                 unitPtr->ModulePath))
        return false;
  }
  return true;
}

struct MacroSource {
  std::string Name;
  std::string Text;
  std::string Display;
  uint32_t Line = 0;
};

static llvm::SmallVector<MacroSource, 0>
collectMacroSources(const TokenizedBuffer &tokens) {
  llvm::SmallVector<MacroSource, 0> result;
  for (uint32_t i = 0; i + 1 < tokens.size(); ++i) {
    const Token &token = tokens.getToken(TokenIndex(i));
    if (token.Kind != TokenKind::Identifier ||
        tokens.getSpelling(TokenIndex(i)) != "macro")
      continue;
    const Token &nameToken = tokens.getToken(TokenIndex(i + 1));
    if (nameToken.Kind != TokenKind::GlobalName)
      continue;
    uint32_t open = i + 2;
    while (open < tokens.size() &&
           tokens.getToken(TokenIndex(open)).Kind != TokenKind::LBrace)
      ++open;
    if (open >= tokens.size())
      continue;
    unsigned depth = 0;
    uint32_t close = open;
    for (; close < tokens.size(); ++close) {
      TokenKind kind = tokens.getToken(TokenIndex(close)).Kind;
      if (kind == TokenKind::LBrace)
        ++depth;
      else if (kind == TokenKind::RBrace) {
        if (--depth == 0)
          break;
      }
    }
    if (close >= tokens.size())
      continue;
    MacroSource source;
    source.Name = tokens.getSpelling(TokenIndex(i + 1)).drop_front().str();
    source.Line = tokens.getLine(TokenIndex(i));
    uint32_t previousLine = 0;
    for (uint32_t j = i; j <= close; ++j) {
      TokenIndex index(j);
      uint32_t line = tokens.getLine(index);
      if (!source.Text.empty())
        source.Text += line != previousLine ? '\n' : ' ';
      source.Text += tokens.getSpelling(index).str();
      previousLine = line;
    }
    result.push_back(std::move(source));
    i = close;
  }
  return result;
}

static std::unique_ptr<MetaExports>
buildCachedMetaExports(ModuleUnit &unit, semir::Module &module,
                       SourceManager &sourceManager,
                       DiagnosticEngine &diagnostics) {
  auto exports = std::make_unique<MetaExports>();
  for (const semir::MetaItem &item : module.MetaItems) {
    if (item.Text.empty() || item.Kind == semir::MetaItemKind::Template)
      continue;
    FileID file = sourceManager.addBuffer(
        ("<cache>." + module.Names.get(item.Name)).str(), item.Text);
    TokenizedBuffer tokens = Lexer::tokenize(sourceManager, file, diagnostics);
    auto buffer = std::make_unique<TokenizedBuffer>(std::move(tokens));
    TokenIndex nameIndex;
    TokenIndex paramsBegin;
    TokenIndex paramsEnd;
    TokenIndex bodyOpen;
    TokenIndex bodyClose;
    unsigned depth = 0;
    for (uint32_t i = 0; i != buffer->size(); ++i) {
      TokenIndex index(i);
      const Token &token = buffer->getToken(index);
      if (!nameIndex.isValid() && token.Kind == TokenKind::GlobalName) {
        llvm::StringRef spelling = buffer->getSpelling(index);
        if (spelling.drop_front() == module.Names.get(item.Name))
          nameIndex = index;
        continue;
      }
      if (!nameIndex.isValid())
        continue;
      if (!paramsBegin.isValid() && token.Kind == TokenKind::LParen) {
        paramsBegin = index;
        depth = 1;
        continue;
      }
      if (paramsBegin.isValid() && !paramsEnd.isValid()) {
        if (token.Kind == TokenKind::LParen)
          ++depth;
        else if (token.Kind == TokenKind::RParen) {
          if (--depth == 0)
            paramsEnd = index;
        }
        continue;
      }
      if (paramsEnd.isValid() && !bodyOpen.isValid() &&
          token.Kind == TokenKind::LBrace) {
        bodyOpen = index;
        depth = 1;
        continue;
      }
      if (bodyOpen.isValid() && !bodyClose.isValid()) {
        if (token.Kind == TokenKind::LBrace)
          ++depth;
        else if (token.Kind == TokenKind::RBrace) {
          if (--depth == 0) {
            bodyClose = index;
            break;
          }
        }
      }
    }
    if (!nameIndex.isValid() || !paramsBegin.isValid() ||
        !paramsEnd.isValid() || !bodyOpen.isValid() || !bodyClose.isValid())
      continue;
    if (item.Kind == semir::MetaItemKind::MetaFunction) {
      MetaFunctionDefinition definition;
      definition.Name = module.Names.get(item.Name).str();
      definition.Tokens = buffer.get();
      definition.Begin = TokenIndex(0);
      definition.End = bodyClose;
      definition.ParamsBegin = TokenIndex(paramsBegin.getRawEncoding() + 1);
      definition.ParamsEnd = TokenIndex(paramsEnd.getRawEncoding() - 1);
      definition.BodyOpen = bodyOpen;
      definition.BodyClose = bodyClose;
      exports->MetaFunctions.try_emplace(definition.Name,
                                         std::move(definition));
    } else if (item.Kind == semir::MetaItemKind::ProcMacro) {
      ProcMacroDefinition definition;
      definition.Name = module.Names.get(item.Name).str();
      definition.Tokens = buffer.get();
      definition.Begin = TokenIndex(0);
      definition.End = bodyClose;
      definition.ParamsBegin = TokenIndex(paramsBegin.getRawEncoding() + 1);
      definition.ParamsEnd = TokenIndex(paramsEnd.getRawEncoding() - 1);
      definition.BodyOpen = bodyOpen;
      definition.BodyClose = bodyClose;
      exports->ProcMacros.try_emplace(definition.Name, std::move(definition));
    }
    unit.MetaBuffers.push_back(std::move(buffer));
  }
  return exports;
}

ModuleUnit *ModuleCompiler::compile(llvm::StringRef path,
                                    llvm::StringRef modulePath, bool allowCache,
                                    bool interfaceOnly) {
  bool builtinMeta = path == "pllvm.meta";
  bool builtinLibc = libc::isLibcPackage(path);
  bool builtin = builtinMeta || builtinLibc;
  std::string interfacePath;
  if (!builtin) {
    if (llvm::sys::fs::is_directory(path)) {
      llvm::SmallString<256> candidate(path);
      llvm::sys::path::append(candidate, "lib.plli");
      if (llvm::sys::fs::exists(candidate))
        interfacePath = candidate.str().str();
      if (interfacePath.empty()) {
        candidate = path;
        llvm::sys::path::append(candidate, "root.plli");
        if (llvm::sys::fs::exists(candidate))
          interfacePath = candidate.str().str();
      }
    } else if (llvm::StringRef(path).ends_with(".plli")) {
      interfacePath = path.str();
    }
  }
  std::string canonical =
      builtin ? path.str()
              : canonicalPath(interfacePath.empty() ? path : interfacePath);
  std::string modulePathText = modulePath.str();
  if (!interfacePath.empty()) {
    if (auto it = ByPath.find(canonical); it != ByPath.end()) {
      if (it->second->InProgress) {
        Diagnostics.report(DiagnosticID::err_import_cycle, SourceLocation(),
                           {modulePath.str()});
        return nullptr;
      }
      return it->second;
    }
    auto bufferOrErr = llvm::MemoryBuffer::getFile(interfacePath);
    if (!bufferOrErr) {
      Diagnostics.report(DiagnosticID::err_invalid_interface, SourceLocation(),
                         {interfacePath, bufferOrErr.getError().message()});
      return nullptr;
    }
    std::string target = OptionsRef.Target;
    if (target.empty())
      target = llvm::sys::getDefaultTargetTriple();
    llvm::StringRef text = (*bufferOrErr)->getBuffer();
    if (!semir::interfaceIsCompatible(text, modulePath, target, DataLayout,
                                      cacheConfiguration())) {
      Diagnostics.report(DiagnosticID::err_invalid_interface, SourceLocation(),
                         {interfacePath, "incompatible target, configuration, "
                                         "or interface version"});
      return nullptr;
    }
    auto interfaceOrErr = semir::readInterface(text);
    if (!interfaceOrErr) {
      Diagnostics.report(
          DiagnosticID::err_invalid_interface, SourceLocation(),
          {interfacePath, llvm::toString(interfaceOrErr.takeError())});
      return nullptr;
    }
    auto unitOwned = std::make_unique<ModuleUnit>();
    ModuleUnit &unit = *unitOwned;
    unit.Path = canonical;
    unit.ModulePath = modulePath.str();
    unit.Interface = std::move(*interfaceOrErr);
    unit.Interface->ModulePath = unit.ModulePath;
    unit.CacheHash = unit.Interface->CacheHash;
    unit.CompileTimeExports = buildCachedMetaExports(
        unit, *unit.Interface, SourceManagerRef, Diagnostics);
    unit.InProgress = false;
    unit.Compiled = true;
    ModuleUnit *unitPtr = unitOwned.get();
    Units.push_back(std::move(unitOwned));
    ByPath[canonical] = unitPtr;
    return unitPtr;
  }
  if (!builtin) {
    std::string pathError;
    if (!validateModulePath(modulePathText, pathError)) {
      Diagnostics.report(DiagnosticID::err_invalid_module_path,
                         SourceLocation(),
                         {modulePathText + " (" + pathError + ")"});
      return nullptr;
    }
    llvm::StringRef stem = llvm::sys::path::stem(path);
    llvm::StringRef last = llvm::StringRef(modulePathText).rsplit('.').second;
    if (last.empty())
      last = modulePathText;
    if (!isRootFileStem(stem) && last != stem) {
      Diagnostics.report(DiagnosticID::err_module_stem, SourceLocation(),
                         {modulePathText, stem.str()});
      return nullptr;
    }
  }

  auto moduleIt = ModuleSources.find(modulePathText);
  if (moduleIt != ModuleSources.end() && moduleIt->second != canonical) {
    Diagnostics.report(DiagnosticID::err_duplicate_module, SourceLocation(),
                       {modulePathText, moduleIt->second, canonical});
    return nullptr;
  }
  auto sourceIt = SourceModules.find(canonical);
  if (sourceIt != SourceModules.end() && sourceIt->second != modulePathText) {
    Diagnostics.report(DiagnosticID::err_module_identity, SourceLocation(),
                       {canonical, sourceIt->second, modulePathText});
    return nullptr;
  }
  ModuleSources[modulePathText] = canonical;
  SourceModules[canonical] = modulePathText;

  if (auto it = ByPath.find(canonical); it != ByPath.end()) {
    if (it->second->InProgress) {
      Diagnostics.report(DiagnosticID::err_import_cycle, SourceLocation(),
                         {modulePath.str()});
      return nullptr;
    }
    return it->second;
  }

  auto unitOwned = std::make_unique<ModuleUnit>();
  ModuleUnit &unit = *unitOwned;
  unit.Path = canonical;
  unit.ModulePath = modulePath.str();
  unit.InProgress = true;
  Units.push_back(std::move(unitOwned));
  ByPath[canonical] = &unit;

  uint64_t cacheSourceHash =
      builtinLibc ? static_cast<uint64_t>(
                        llvm::hash_value(libc::getLibcPackageSource(path)))
                  : (builtin ? 0 : sourceHash(canonical));

  FileID file;
  if (builtinMeta) {
    file =
        SourceManagerRef.addBuffer("pllvm.meta", meta::getMetaPackageSource());
  } else if (builtinLibc) {
    llvm::StringRef source = libc::getLibcPackageSource(path);
    if (source.empty()) {
      Diagnostics.report(DiagnosticID::err_unknown_libc_area, SourceLocation(),
                         {path.str()});
      return nullptr;
    }
    file = SourceManagerRef.addBuffer(canonical, source);
  } else {
    auto fileOrErr = SourceManagerRef.addFile(canonical);
    if (!fileOrErr) {
      llvm::errs() << "pllvm: " << llvm::toString(fileOrErr.takeError())
                   << '\n';
      return nullptr;
    }
    file = *fileOrErr;
  }
  Config config;
  std::string targetTriple = OptionsRef.Target;
  if (targetTriple.empty())
    targetTriple = llvm::sys::getDefaultTargetTriple();
  std::string expandedFeatures = expandTargetFeatures(
      targetTriple, OptionsRef.TargetCPU, OptionsRef.TargetFeatures);
  config.setTarget(targetTriple);
  config.setTargetCPU(OptionsRef.TargetCPU);
  config.setTargetFeatures(expandedFeatures);
  for (const std::string &definition : OptionsRef.CFG) {
    size_t equals = definition.find('=');
    if (equals == std::string::npos) {
      config.define(definition);
      continue;
    }
    llvm::StringRef name = llvm::StringRef(definition).take_front(equals);
    llvm::StringRef value = llvm::StringRef(definition).drop_front(equals + 1);
    if (name == "feature")
      config.defineFeature(value);
    else
      config.define(name, value);
  }
  TokenizedBuffer tokens = Lexer::tokenize(SourceManagerRef, file, Diagnostics);
  tokens = pruneConditionalTokens(tokens, config, Diagnostics);
  bool cacheDependencies = !OptionsRef.EmitLLVM && !OptionsRef.EmitLLVMText &&
                           !OptionsRef.EmitAsm && !OptionsRef.EmitObj &&
                           !OptionsRef.Compile && OptionsRef.LTO.empty();
  llvm::SmallVector<MacroSource, 0> localMacroSources =
      builtinMeta || builtinLibc ? llvm::SmallVector<MacroSource, 0>()
                                 : collectMacroSources(tokens);
  llvm::SmallVector<MacroSource, 0> importedMacroSources;
  std::optional<ExpandedTokens> expandedHolder;
  if (!builtinMeta && !builtinLibc) {
    TokenizedBuffer probeTokens = tokens;
    DiagnosticEngine probeDiagnostics(SourceManagerRef);
    ParsedFile probe = Parser::parseTokens(
        SourceManagerRef, std::move(probeTokens), probeDiagnostics);
    std::string probePackage = packageNameFor(modulePathText, canonical);
    for (const ImportSpec &spec : collectImports(probe, false)) {
      if (llvm::StringRef(spec.Path).starts_with("pllvm.meta") ||
          libc::isLibcPackage(spec.Path))
        continue;
      std::string fullPath = spec.Path;
      std::string localPath = spec.Path;
      if (llvm::StringRef(spec.Path).contains('.')) {
        llvm::StringRef prefix = llvm::StringRef(spec.Path).split('.').first;
        if (isMappedPackage(prefix))
          localPath = llvm::StringRef(spec.Path).drop_front(prefix.size() + 1);
      } else if (!probePackage.empty() && !isMappedPackage(spec.Path)) {
        fullPath = probePackage + "." + spec.Path;
      }
      std::string resolved = resolveImport(canonical, fullPath, localPath);
      if (resolved.empty() && fullPath != spec.Path)
        resolved = resolveImport(canonical, spec.Path, spec.Path);
      if (resolved.empty())
        continue;
      ModuleUnit *dependency =
          compile(resolved, fullPath, cacheDependencies, !LinkMode);
      if (!dependency || !dependency->Interface)
        continue;
      for (const semir::MetaItem &item : dependency->Interface->MetaItems) {
        if (item.Kind != semir::MetaItemKind::Macro || item.Text.empty())
          continue;
        std::string macroName =
            dependency->Interface->Names.get(item.Name).str();
        llvm::SmallVector<std::string, 4> exposed;
        if (!spec.Selected.empty()) {
          for (const auto &selected : spec.Selected)
            if (selected.first == macroName)
              exposed.push_back(selected.second.empty() ? selected.first
                                                        : selected.second);
        } else {
          exposed.push_back(macroName);
        }
        if (!spec.Path.empty())
          exposed.push_back(spec.Path + "." + macroName);
        if (!spec.Alias.empty())
          exposed.push_back(spec.Alias + "." + macroName);
        llvm::StringSet<> seen;
        for (const std::string &name : exposed) {
          if (name.empty() || !seen.insert(name).second)
            continue;
          MacroSource source;
          source.Name = name;
          source.Text = item.Text;
          source.Display =
              item.Origin.empty() ? dependency->ModulePath : item.Origin;
          source.Line = item.OriginLine;
          std::string from = "@" + macroName;
          std::string to = "@" + name;
          size_t position = source.Text.find(from);
          if (position != std::string::npos)
            source.Text.replace(position, from.size(), to);
          importedMacroSources.push_back(std::move(source));
        }
      }
    }
    llvm::SmallVector<MacroOrigin, 0> origins;
    if (!importedMacroSources.empty()) {
      std::string combined = SourceManagerRef.getBuffer(file).str();
      for (const MacroSource &source : importedMacroSources) {
        combined += "\n";
        uint32_t begin = static_cast<uint32_t>(combined.size());
        combined += source.Text;
        std::string display = source.Display;
        if (source.Line != 0)
          display += ":" + std::to_string(source.Line);
        origins.push_back(
            {begin, static_cast<uint32_t>(combined.size()), display});
      }
      FileID combinedFile = SourceManagerRef.addBuffer(
          SourceManagerRef.getDisplayName(file), combined);
      tokens = Lexer::tokenize(SourceManagerRef, combinedFile, Diagnostics);
    }
    expandedHolder = expandHygienicMacros(tokens, Diagnostics, origins);
  } else {
    expandedHolder = expandHygienicMacros(tokens, Diagnostics);
  }
  ExpandedTokens expanded = std::move(*expandedHolder);
  ParsedFile parsed =
      Parser::parseTokens(SourceManagerRef, std::move(expanded.Tokens),
                          Diagnostics, expanded.Insertions);
  if (Diagnostics.hasErrors())
    return nullptr;
  unit.Parsed = std::make_unique<ParsedFile>(std::move(parsed));

  if (!OptionsRef.CacheDir.empty()) {
    llvm::SmallVector<std::string, 0> cHeaders;
    collectImportCHeaders(*unit.Parsed, cHeaders);
    if (!cHeaders.empty()) {
      codegen::CImportOptions cOptions;
      cOptions.TargetTriple = targetTriple;
      llvm::SmallString<256> cSourcePath(canonical);
      llvm::sys::path::remove_filename(cSourcePath);
      cOptions.SourceDirectory = cSourcePath.str().str();
      cOptions.IncludePaths.assign(OptionsRef.SearchPaths.begin(),
                                   OptionsRef.SearchPaths.end());
      cOptions.IncludePaths.append(OptionsRef.CIncludePaths.begin(),
                                   OptionsRef.CIncludePaths.end());
      cOptions.SystemIncludePaths.assign(OptionsRef.SystemSearchPaths.begin(),
                                         OptionsRef.SystemSearchPaths.end());
      cOptions.Defines.assign(OptionsRef.CDefines.begin(),
                              OptionsRef.CDefines.end());
      cOptions.Standard = OptionsRef.CStandard;
      uint64_t cHash =
          codegen::CImporter::headerSetFingerprint(cOptions, cHeaders);
      if (cHash != 0)
        cacheSourceHash = llvm::hash_combine(cacheSourceHash, cHash);
    }
  }

  llvm::SmallVector<ImportedModule, 0> interfaces;
  std::string currentPackage = packageNameFor(modulePathText, canonical);
  for (const ImportSpec &spec : collectImports(*unit.Parsed, true)) {
    if (llvm::StringRef(spec.Path).starts_with("pllvm.meta")) {
      ImportedModule imported;
      ensureMetaInterface();
      ModuleUnit *dependency = compile("pllvm.meta", "pllvm.meta", false, true);
      if (!dependency)
        return nullptr;
      imported.Module = dependency->Interface.get();
      imported.Meta = dependency->CompileTimeExports.get();
      imported.Location = spec.Location;
      imported.Path = spec.Path;
      interfaces.push_back(std::move(imported));
      continue;
    }
    if (libc::isLibcPackage(spec.Path)) {
      std::string libcTriple = OptionsRef.Target;
      if (libcTriple.empty())
        libcTriple = llvm::sys::getDefaultTargetTriple();
      llvm::Triple parsedTriple(libcTriple);
      if (OptionsRef.Freestanding ||
          parsedTriple.getOS() == llvm::Triple::UnknownOS) {
        Diagnostics.report(
            DiagnosticID::err_c_abi, spec.Location,
            {"the pllvm.libc package is not available for freestanding "
             "targets"});
        return nullptr;
      }
      ModuleUnit *dependency =
          compile(spec.Path, spec.Path,
                  !OptionsRef.CacheDir.empty() && !builtinMeta, true);
      if (!dependency)
        return nullptr;
      ImportedModule imported;
      imported.Module = dependency->Interface.get();
      imported.Location = spec.Location;
      imported.Range = spec.Range;
      imported.Path = spec.Path;
      imported.Alias = spec.Alias;
      imported.Selected.append(spec.Selected.begin(), spec.Selected.end());
      imported.SelectedRanges.append(spec.SelectedRanges.begin(),
                                     spec.SelectedRanges.end());
      imported.Glob = spec.Glob;
      interfaces.push_back(std::move(imported));
      continue;
    }
    std::string fullPath = spec.Path;
    std::string localPath = spec.Path;
    if (llvm::StringRef(spec.Path).contains('.')) {
      llvm::StringRef prefix = llvm::StringRef(spec.Path).split('.').first;
      if (isMappedPackage(prefix))
        localPath = llvm::StringRef(spec.Path).drop_front(prefix.size() + 1);
    } else if (!currentPackage.empty() && !isMappedPackage(spec.Path)) {
      fullPath = currentPackage + "." + spec.Path;
    }
    std::string resolved = resolveImport(canonical, fullPath, localPath);
    if (resolved.empty() && fullPath != spec.Path)
      resolved = resolveImport(canonical, spec.Path, spec.Path);
    if (resolved.empty()) {
      Diagnostics.report(DiagnosticID::err_import_not_found, spec.Location,
                         {spec.Path});
      return nullptr;
    }
    ModuleUnit *dependency =
        compile(resolved, fullPath, cacheDependencies, !LinkMode);
    if (!dependency)
      return nullptr;
    ImportedModule imported;
    imported.Module = dependency->Interface.get();
    imported.Meta = dependency->CompileTimeExports.get();
    imported.Location = spec.Location;
    imported.Range = spec.Range;
    imported.Path = spec.Path;
    imported.Alias = spec.Alias;
    imported.Selected.append(spec.Selected.begin(), spec.Selected.end());
    imported.SelectedRanges.append(spec.SelectedRanges.begin(),
                                   spec.SelectedRanges.end());
    imported.Glob = spec.Glob;
    interfaces.push_back(std::move(imported));
  }

  uint64_t combinedHash = cacheSourceHash;
  for (const ImportedModule &import : interfaces)
    if (import.Module && import.Module->CacheHash != 0)
      combinedHash = llvm::hash_combine(combinedHash, import.Module->CacheHash);
  unit.CacheHash = combinedHash;
  if (allowCache && (!builtin || builtinLibc) && !OptionsRef.CacheDir.empty()) {
    llvm::SmallString<256> interfacePath =
        cachePath(canonical, modulePathText, ".plli", unit.CacheHash);
    llvm::SmallString<256> objectPath =
        cachePath(canonical, modulePathText, ".o", unit.CacheHash);
    if (llvm::sys::fs::exists(interfacePath) &&
        (builtinLibc || llvm::sys::fs::exists(objectPath))) {
      auto bufferOrErr = llvm::MemoryBuffer::getFile(interfacePath);
      if (bufferOrErr) {
        std::string target = OptionsRef.Target;
        if (target.empty())
          target = llvm::sys::getDefaultTargetTriple();
        llvm::StringRef text = (*bufferOrErr)->getBuffer();
        if (semir::interfaceIsCompatible(text, modulePathText, target,
                                         DataLayout, cacheConfiguration())) {
          auto interfaceOrErr = semir::readInterface(text);
          if (interfaceOrErr) {
            unit.Interface = std::move(*interfaceOrErr);
            unit.CacheHash = unit.Interface->CacheHash;
            unit.CompileTimeExports = buildCachedMetaExports(
                unit, *unit.Interface, SourceManagerRef, Diagnostics);
            if (!builtinLibc)
              unit.ObjectPath = objectPath.str().str();
            unit.InProgress = false;
            unit.Compiled = true;
            if (OptionsRef.Verbose)
              llvm::errs() << "pllvm: cache hit for " << canonical << "\n";
            return &unit;
          }
          llvm::consumeError(interfaceOrErr.takeError());
        }
      }
    }
  }

  SemaOptions semaOptions;
  semaOptions.TargetTriple = targetTriple;
  semaOptions.DataLayout = DataLayout;
  semaOptions.TargetCPU = OptionsRef.TargetCPU;
  semaOptions.TargetFeatures = expandedFeatures;
  semaOptions.TuneCPU = OptionsRef.TuneCPU;
  semaOptions.OptLevel = OptionsRef.OptLevel;
  semaOptions.ModulePath = modulePath.str();
  llvm::SmallString<256> sourcePath(canonical);
  llvm::sys::path::remove_filename(sourcePath);
  semaOptions.SourceDirectory = sourcePath.str().str();
  semaOptions.SourceFilename = SourceManagerRef.getDisplayName(file);
  semaOptions.CIncludePaths.assign(OptionsRef.SearchPaths.begin(),
                                   OptionsRef.SearchPaths.end());
  semaOptions.CIncludePaths.append(OptionsRef.CIncludePaths.begin(),
                                   OptionsRef.CIncludePaths.end());
  semaOptions.CSystemIncludePaths.assign(OptionsRef.SystemSearchPaths.begin(),
                                         OptionsRef.SystemSearchPaths.end());
  semaOptions.CDefines.assign(OptionsRef.CDefines.begin(),
                              OptionsRef.CDefines.end());
  semaOptions.CStandard = OptionsRef.CStandard;
  semaOptions.CCacheDir = OptionsRef.CacheDir;
  semaOptions.Verbose = OptionsRef.Verbose;
  semaOptions.Config.append(OptionsRef.CFG.begin(), OptionsRef.CFG.end());
  semaOptions.DefaultNounwind = OptionsRef.DefaultNounwind;
  semaOptions.DefaultNoundef = OptionsRef.DefaultNoundef;
  semaOptions.TemplateInstantiationDepth = OptionsRef.TemplateDepth;
  semaOptions.ImportedModules = interfaces;

  Sema sema(SourceManagerRef, *unit.Parsed, Diagnostics, semaOptions);
  auto semaResult = sema.run();
  if (!semaResult) {
    llvm::consumeError(semaResult.takeError());
    return nullptr;
  }
  unit.Interface = std::make_unique<semir::Module>(std::move(*semaResult));
  unit.Interface->ModulePath = modulePathText;
  unit.Interface->TargetTriple = targetTriple;
  unit.Interface->DataLayout = DataLayout;
  unit.Interface->Configuration = cacheConfiguration();
  unit.Interface->CacheHash = unit.CacheHash;
  unit.CompileTimeExports = sema.takeMetaExports();
  for (const MacroSource &source : localMacroSources) {
    semir::MetaItem item;
    item.Name = unit.Interface->Names.add(source.Name);
    item.Kind = semir::MetaItemKind::Macro;
    item.Text = source.Text;
    item.Origin = SourceManagerRef.getDisplayName(file);
    item.OriginLine = source.Line;
    unit.Interface->MetaItems.push_back(std::move(item));
  }
  if (interfaceOnly) {
    if (builtinLibc && allowCache && !OptionsRef.CacheDir.empty()) {
      llvm::sys::fs::create_directories(OptionsRef.CacheDir);
      llvm::SmallString<256> interfacePath =
          cachePath(canonical, modulePathText, ".plli", unit.CacheHash);
      std::error_code ec;
      llvm::raw_fd_ostream interfaceStream(interfacePath, ec,
                                           llvm::sys::fs::OF_None);
      if (!ec) {
        std::string target = OptionsRef.Target;
        if (target.empty())
          target = llvm::sys::getDefaultTargetTriple();
        semir::writeInterface(*unit.Interface, unit.ModulePath, target,
                              DataLayout, cacheConfiguration(),
                              interfaceStream);
      }
    }
    unit.InProgress = false;
    unit.Compiled = true;
    return &unit;
  }

  LoweringOptions loweringOptions;
  loweringOptions.TargetTriple = targetTriple;
  loweringOptions.DataLayout = DataLayout;
  loweringOptions.ModuleName = modulePath.str();
  loweringOptions.SourceFilename = canonical;
  loweringOptions.TargetCPU = OptionsRef.TargetCPU;
  loweringOptions.TargetFeatures = OptionsRef.TargetFeatures;
  loweringOptions.TuneCPU = OptionsRef.TuneCPU;
  loweringOptions.DebugInfo = OptionsRef.DebugInfo;
  loweringOptions.DebugLineTablesOnly = OptionsRef.DebugLineTablesOnly;
  loweringOptions.DebugPubnames = OptionsRef.DebugPubnames;
  loweringOptions.DebugCodeView = OptionsRef.DebugCodeView;
  loweringOptions.SplitDwarf = OptionsRef.SplitDwarf;
  loweringOptions.DebugCompilationDir = OptionsRef.DebugCompilationDir;
  if (OptionsRef.SplitDwarf) {
    llvm::SmallString<256> dwoPath;
    if (allowCache && !builtin && !OptionsRef.CacheDir.empty()) {
      dwoPath = cachePath(canonical, modulePathText, ".o", unit.CacheHash);
      llvm::sys::path::replace_extension(dwoPath, "dwo");
    } else if (LinkMode) {
      dwoPath = OutputPath;
      llvm::sys::path::replace_extension(dwoPath, "");
      std::string sanitized = modulePathText;
      for (char &c : sanitized)
        if (c == '.')
          c = '-';
      dwoPath += "." + sanitized + ".dwo";
    } else {
      dwoPath = OutputPath;
      llvm::sys::path::replace_extension(dwoPath, "dwo");
    }
    unit.SplitDwarfName = llvm::sys::path::filename(dwoPath).str();
    loweringOptions.SplitDwarfFile = unit.SplitDwarfName;
  }
  if (!OptionsRef.DwarfVersion.empty()) {
    unsigned version = 4;
    llvm::StringRef(OptionsRef.DwarfVersion).getAsInteger(10, version);
    loweringOptions.DwarfVersion = version;
  }
  loweringOptions.DefaultNounwind = OptionsRef.DefaultNounwind;
  loweringOptions.DefaultNoundef = OptionsRef.DefaultNoundef;
  if (!OptionsRef.DefaultFastMath.empty()) {
    uint16_t flags = 0;
    llvm::SmallVector<llvm::StringRef, 8> parts;
    llvm::StringRef(OptionsRef.DefaultFastMath).split(parts, ',');
    for (llvm::StringRef part : parts) {
      part = part.trim();
      if (part == "fast")
        flags |= 0x7f;
      else if (part == "nnan")
        flags |= 1 << 1;
      else if (part == "ninf")
        flags |= 1 << 2;
      else if (part == "nsz")
        flags |= 1 << 3;
      else if (part == "arcp")
        flags |= 1 << 4;
      else if (part == "contract")
        flags |= 1 << 5;
      else if (part == "afn")
        flags |= 1 << 6;
      else if (part == "reassoc")
        flags |= 1;
    }
    loweringOptions.DefaultFastMathFlags = flags;
  }
  auto moduleOrErr = lowerToLLVM(*unit.Interface, Context, loweringOptions);
  if (!moduleOrErr) {
    llvm::errs() << "pllvm: " << llvm::toString(moduleOrErr.takeError())
                 << '\n';
    return nullptr;
  }
  unit.LLVM = std::move(*moduleOrErr);
  codegen::applyTargetAttributes(*unit.LLVM, makeTargetSettings(OptionsRef));

  // For IR outputs the frontend applies PGO passes so the emitted IR carries
  // profile metadata. Object, assembly, and executable outputs leave PGO to
  // the clang driver, avoiding double instrumentation/use.
  const bool frontendPgo = OptionsRef.EmitLLVM || OptionsRef.EmitLLVMText;
  if (frontendPgo && (OptionsRef.PgoGenerate || !OptionsRef.PgoUse.empty() ||
                      !OptionsRef.PgoSample.empty())) {
    llvm::LoopAnalysisManager loopAnalyses;
    llvm::FunctionAnalysisManager functionAnalyses;
    llvm::CGSCCAnalysisManager cgsccAnalyses;
    llvm::ModuleAnalysisManager moduleAnalyses;
    llvm::PassBuilder passBuilder(Context);
    passBuilder.registerModuleAnalyses(moduleAnalyses);
    passBuilder.registerCGSCCAnalyses(cgsccAnalyses);
    passBuilder.registerFunctionAnalyses(functionAnalyses);
    passBuilder.registerLoopAnalyses(loopAnalyses);
    passBuilder.crossRegisterProxies(loopAnalyses, functionAnalyses,
                                     cgsccAnalyses, moduleAnalyses);
    llvm::ModulePassManager passManager;
    if (OptionsRef.PgoGenerate) {
      passManager.addPass(llvm::PGOInstrumentationGen(
          OptionsRef.PgoContextSensitive ? llvm::PGOInstrumentationType::CSFDO
                                         : llvm::PGOInstrumentationType::FDO));
      passManager.addPass(llvm::InstrProfilingLoweringPass());
    }
    if (!OptionsRef.PgoUse.empty())
      passManager.addPass(llvm::PGOInstrumentationUse(
          OptionsRef.PgoUse, "", OptionsRef.PgoContextSensitive));
    if (!OptionsRef.PgoSample.empty()) {
      for (llvm::Function &function : *unit.LLVM)
        if (!function.isDeclaration())
          function.addFnAttr("use-sample-profile");
      passManager.addPass(llvm::SampleProfileLoaderPass(OptionsRef.PgoSample));
    }
    passManager.run(*unit.LLVM, moduleAnalyses);
  }
  if (allowCache && !OptionsRef.CacheDir.empty()) {
    llvm::sys::fs::create_directories(OptionsRef.CacheDir);
    llvm::SmallString<256> interfacePath =
        cachePath(canonical, modulePathText, ".plli", unit.CacheHash);
    std::error_code ec;
    llvm::raw_fd_ostream interfaceStream(interfacePath, ec,
                                         llvm::sys::fs::OF_None);
    if (!ec) {
      std::string target = OptionsRef.Target;
      if (target.empty())
        target = llvm::sys::getDefaultTargetTriple();
      semir::writeInterface(*unit.Interface, unit.ModulePath, target,
                            DataLayout, cacheConfiguration(), interfaceStream);
    }
    llvm::SmallString<256> objectPath =
        cachePath(canonical, modulePathText, ".o", unit.CacheHash);
    Options objectOptions = OptionsRef;
    objectOptions.EmitObj = true;
    objectOptions.EmitAsm = false;
    objectOptions.EmitLLVM = false;
    objectOptions.EmitLLVMText = false;
    objectOptions.Strip.clear();
    if (llvm::Error error = codegen::writeModule(
            *unit.LLVM, objectPath, makeEmissionSettings(objectOptions))) {
      llvm::consumeError(std::move(error));
    } else {
      unit.ObjectPath = objectPath.str().str();
    }
  }
  unit.InProgress = false;
  unit.Compiled = true;
  return &unit;
}

std::string resolveInterfaceModule(llvm::StringRef module,
                                   llvm::ArrayRef<std::string> packages) {
  for (const std::string &mapping : packages) {
    size_t equals = mapping.find('=');
    if (equals == std::string::npos)
      continue;
    llvm::StringRef name = llvm::StringRef(mapping).take_front(equals);
    llvm::StringRef root = llvm::StringRef(mapping).drop_front(equals + 1);
    if (module != name && !module.starts_with((name + ".").str()))
      continue;
    llvm::StringRef relative = module.drop_front(name.size());
    if (relative.starts_with("."))
      relative = relative.drop_front();
    llvm::SmallVector<llvm::SmallString<256>, 4> candidates;
    if (relative.empty()) {
      if (root.ends_with(".plli"))
        candidates.emplace_back(root);
      llvm::SmallString<256> candidate(root);
      llvm::sys::path::append(candidate, "lib.plli");
      candidates.push_back(candidate);
      candidate = root;
      llvm::sys::path::append(candidate, "src");
      llvm::sys::path::append(candidate, "lib.plli");
      candidates.push_back(candidate);
      candidate = root;
      llvm::sys::path::append(candidate, "root.plli");
      candidates.push_back(candidate);
    } else {
      llvm::SmallString<128> path(relative);
      for (char &c : path)
        if (c == '.')
          c = '/';
      llvm::SmallString<256> candidate(root);
      llvm::sys::path::append(candidate, "src", path);
      llvm::sys::path::replace_extension(candidate, ".plli");
      candidates.push_back(candidate);
      candidate = root;
      llvm::sys::path::append(candidate, path);
      llvm::sys::path::replace_extension(candidate, ".plli");
      candidates.push_back(candidate);
    }
    for (const auto &candidate : candidates)
      if (llvm::sys::fs::exists(candidate))
        return candidate.str().str();
  }
  return {};
}

int compileProgram(const Options &options, llvm::StringRef input) {
  if (!options.Dialect.empty()) {
    unsigned dialect = 0;
    if (llvm::StringRef(options.Dialect).getAsInteger(10, dialect) ||
        dialect != LLVM_VERSION_MAJOR) {
      llvm::errs() << "pllvm: source requires LLVM dialect " << options.Dialect
                   << ", but the compiler targets LLVM " << LLVM_VERSION_MAJOR
                   << '\n';
      return 1;
    }
  }
  SourceManager sourceManager;
  for (llvm::StringRef path : options.SearchPaths)
    sourceManager.addSearchPath(path);
  for (llvm::StringRef path : options.SystemSearchPaths)
    sourceManager.addSearchPath(path);
  for (llvm::StringRef remap : options.PathRemaps) {
    size_t equals = remap.find('=');
    if (equals != llvm::StringRef::npos)
      sourceManager.addPathRemap(remap.take_front(equals),
                                 remap.drop_front(equals + 1));
  }

  if (input.ends_with(".plli")) {
    auto bufferOrErr = llvm::MemoryBuffer::getFile(input);
    if (!bufferOrErr) {
      llvm::errs() << "pllvm: cannot read interface '" << input << "'\n";
      return 1;
    }
    llvm::outs() << (*bufferOrErr)->getBuffer();
    return 0;
  }

  DiagnosticEngine diagnostics(sourceManager);
  codegen::initializeTargets();
  auto machineOrErr = codegen::createTargetMachine(
      makeTargetSettings(options),
      codegen::parseOptimizationLevel(options.OptLevel));
  if (!machineOrErr) {
    llvm::errs() << "pllvm: " << llvm::toString(machineOrErr.takeError())
                 << '\n';
    return 1;
  }
  std::string dataLayout =
      (*machineOrErr)->createDataLayout().getStringRepresentation();
  std::string interfaceDataLayout = dataLayout;
  std::string output = defaultOutputPath(input, options);
  bool link = !options.Check && !options.EmitLLVM && !options.EmitLLVMText &&
              !options.EmitAsm && !options.EmitObj && !options.Compile;
  ModuleCompiler compiler(options, sourceManager, diagnostics,
                          std::move(dataLayout), output, link);
  std::string modulePath = options.ModulePath;
  if (modulePath.empty()) {
    llvm::StringRef stem = llvm::sys::path::stem(input);
    modulePath = stem.str();
  }
  std::string interfaceInput;
  if (options.Iface == "dump" && !llvm::sys::fs::exists(input)) {
    interfaceInput = resolveInterfaceModule(input, options.Packages);
    if (!interfaceInput.empty()) {
      modulePath = input.str();
      input = interfaceInput;
    }
  }
  ModuleUnit *mainUnit =
      compiler.compile(input, modulePath, false, options.Check);
  if (!mainUnit || diagnostics.hasErrors()) {
    diagnostics.print(llvm::errs());
    return 1;
  }
  if (diagnostics.getWarningCount() != 0)
    diagnostics.print(llvm::errs());
  if (options.DumpParseTree) {
    if (mainUnit->Parsed)
      dumpParseTree(mainUnit->Parsed->Tokens, mainUnit->Parsed->Tree,
                    llvm::outs());
    return 0;
  }
  if (options.DumpSemIR) {
    semir::dumpSemIR(*mainUnit->Interface, llvm::outs());
    return 0;
  }
  if (!options.Iface.empty()) {
    if (options.Iface != "dump") {
      llvm::errs() << "pllvm: unknown iface command '" << options.Iface
                   << "'\n";
      return 1;
    }
    const semir::Module &interface = *mainUnit->Interface;
    llvm::outs() << "module " << modulePath << "\n";
    for (const semir::ExportedType &type : interface.ExportedTypes)
      llvm::outs() << "type " << interface.Names.get(type.Name) << "\n";
    for (const semir::ExportedConstant &constant : interface.ExportedConstants)
      llvm::outs() << "constant " << interface.Names.get(constant.Name) << "\n";
    for (const semir::MetaItem &item : interface.MetaItems) {
      llvm::StringRef kind = "function";
      if (item.Kind == semir::MetaItemKind::Template)
        kind = "template";
      else if (item.Kind == semir::MetaItemKind::ProcMacro)
        kind = "proc_macro";
      else if (item.Kind == semir::MetaItemKind::Macro)
        kind = "macro";
      llvm::outs() << "meta " << kind << " " << interface.Names.get(item.Name)
                   << "\n";
    }
    for (const semir::Function &function : interface.Functions) {
      if (function.IsImported || function.Link == semir::Linkage::Internal ||
          function.Link == semir::Linkage::Private)
        continue;
      std::string name = interface.Names.get(function.Name).str();
      if (options.Demangle)
        name = demangle(name);
      llvm::outs() << (function.IsDeclaration ? "declare function "
                                              : "function ")
                   << name << "\n";
    }
    for (const semir::Global &global : interface.Globals) {
      if (global.IsImported || global.Link == semir::Linkage::Internal ||
          global.Link == semir::Linkage::Private)
        continue;
      std::string name = interface.Names.get(global.Name).str();
      if (options.Demangle)
        name = demangle(name);
      llvm::outs() << (global.IsDeclaration ? "declare global " : "global ")
                   << name << "\n";
    }
    return 0;
  }
  if (!compiler.checkDuplicateExternalSymbols()) {
    diagnostics.print(llvm::errs());
    return 1;
  }

  std::string headerPath = options.EmitHeaderPath;
  if (headerPath.empty() && options.EmitHeaderDir.empty() &&
      options.EmitHeaderPath.empty() && options.EmitObj &&
      !options.NoEmitHeader &&
      (mainUnit->Interface->CHeaderName.size() != 0 ||
       mainUnit->Interface->HasCExports)) {
    llvm::StringRef moduleName = llvm::StringRef(modulePath).rsplit('.').second;
    if (moduleName.empty())
      moduleName = modulePath;
    llvm::SmallString<256> path(output);
    if (mainUnit->Interface->CHeaderName.empty())
      path = moduleName;
    llvm::sys::path::replace_extension(path, "h");
    if (mainUnit->Interface->CHeaderName.empty()) {
      llvm::SmallString<256> outputDir(output);
      llvm::sys::path::remove_filename(outputDir);
      llvm::sys::path::append(outputDir, path);
      path = outputDir;
    }
    headerPath = path.str().str();
  }
  if (headerPath.empty() && !options.EmitHeaderDir.empty()) {
    std::string headerName = mainUnit->Interface->CHeaderName;
    if (headerName.empty()) {
      llvm::StringRef moduleName =
          llvm::StringRef(modulePath).rsplit('.').second;
      if (moduleName.empty())
        moduleName = modulePath;
      headerName = moduleName.str() + ".h";
    }
    llvm::SmallString<256> path(options.EmitHeaderDir);
    llvm::sys::fs::create_directories(path);
    llvm::sys::path::append(path, headerName);
    headerPath = path.str().str();
  }
  if (!headerPath.empty()) {
    std::error_code ec;
    llvm::raw_fd_ostream headerStream(headerPath, ec, llvm::sys::fs::OF_None);
    if (ec) {
      llvm::errs() << "pllvm: cannot write header '" << headerPath << "'\n";
      return 1;
    }
    std::string headerName = llvm::sys::path::filename(headerPath).str();
    if (!mainUnit->Interface->CHeaderName.empty())
      headerName = mainUnit->Interface->CHeaderName;
    llvm::Error error =
        writeCHeader(*mainUnit->Interface, headerStream, headerName);
    if (error) {
      llvm::errs() << "pllvm: " << llvm::toString(std::move(error)) << '\n';
      return 1;
    }
  }

  if (!options.EmitInterfacePath.empty()) {
    std::error_code ec;
    llvm::raw_fd_ostream interfaceStream(options.EmitInterfacePath, ec,
                                         llvm::sys::fs::OF_None);
    if (ec) {
      llvm::errs() << "pllvm: cannot write interface '"
                   << options.EmitInterfacePath << "'\n";
      return 1;
    }
    std::string interfaceTarget = options.Target;
    if (interfaceTarget.empty())
      interfaceTarget = llvm::sys::getDefaultTargetTriple();
    semir::writeInterface(*mainUnit->Interface, modulePath, interfaceTarget,
                          interfaceDataLayout,
                          mainUnit->Interface->Configuration, interfaceStream);
  }

  if (options.Check)
    return 0;

  llvm::SmallVector<std::string, 0> objects;
  llvm::SmallVector<std::string, 0> temporaryObjects;
  if (!link) {
    if (llvm::Error error = codegen::writeModule(
            *mainUnit->LLVM, output, makeEmissionSettings(options))) {
      llvm::errs() << "pllvm: " << llvm::toString(std::move(error)) << '\n';
      return 1;
    }
    return 0;
  }

  // Executable: emit one object per module and let clang link them.
  bool lto =
      !options.LTO.empty() && options.LTO != "false" && options.LTO != "none";
  unsigned codegenUnits = 1;
  if (!options.CodegenUnits.empty())
    llvm::StringRef(options.CodegenUnits).getAsInteger(10, codegenUnits);
  if (codegenUnits == 0)
    codegenUnits = 1;
  if (lto || options.SplitDwarf)
    codegenUnits = 1;
  for (auto &unitPtr : compiler.getUnits()) {
    ModuleUnit &unit = *unitPtr;
    if (!unit.ObjectPath.empty()) {
      objects.push_back(unit.ObjectPath);
      continue;
    }
    if (!unit.LLVM)
      continue;
    Options objectOptions = options;
    objectOptions.EmitObj = !lto;
    objectOptions.EmitAsm = false;
    objectOptions.EmitLLVM = lto;
    objectOptions.EmitLLVMText = false;
    auto writePartition = [&](llvm::Module &partition) -> llvm::Error {
      llvm::SmallString<128> objectPath;
      if (std::error_code error = llvm::sys::fs::createTemporaryFile(
              "pllvm", lto ? "bc" : "o", objectPath))
        return llvm::createStringError(error,
                                       "cannot create temporary output file");
      codegen::EmissionSettings settings = makeEmissionSettings(objectOptions);
      if (settings.SplitDwarf) {
        llvm::SmallString<256> dwoPath(output);
        llvm::sys::path::remove_filename(dwoPath);
        llvm::sys::path::append(dwoPath, unit.SplitDwarfName);
        settings.SplitDwarfOutput = dwoPath.str().str();
      }
      if (llvm::Error error =
              codegen::writeModule(partition, objectPath, settings))
        return error;
      objects.push_back(objectPath.str().str());
      temporaryObjects.push_back(objectPath.str().str());
      return llvm::Error::success();
    };
    if (llvm::Error error = codegen::emitCodeGenUnits(*unit.LLVM, codegenUnits,
                                                      writePartition)) {
      llvm::errs() << "pllvm: " << llvm::toString(std::move(error)) << '\n';
      return 1;
    }
  }
  llvm::Error linkError =
      codegen::linkExecutable(objects, output, makeLinkSettings(options));
  for (const std::string &object : temporaryObjects)
    llvm::sys::fs::remove(object);
  if (linkError) {
    llvm::errs() << "pllvm: " << llvm::toString(std::move(linkError)) << '\n';
    return 1;
  }
  return 0;
}

} // namespace

int runPgoCommand(const Options &options) {
  auto profdata = llvm::sys::findProgramByName("llvm-profdata");
  if (!profdata) {
    llvm::errs() << "pllvm: llvm-profdata not found\n";
    return 1;
  }
  llvm::SmallVector<llvm::StringRef, 8> arguments;
  arguments.push_back("llvm-profdata");
  arguments.push_back(options.Pgo == "merge" ? "merge" : "show");
  if (!options.Output.empty() && options.Pgo == "merge") {
    arguments.push_back("-o");
    arguments.push_back(options.Output);
  }
  for (const std::string &input : options.Inputs)
    arguments.push_back(input);
  std::string error;
  int result = llvm::sys::ExecuteAndWait(*profdata, arguments, std::nullopt, {},
                                         0, 0, &error);
  if (result != 0 && !error.empty())
    llvm::errs() << "pllvm: " << error << '\n';
  return result;
}

int run(const Options &options) {
  if (!options.Pgo.empty())
    return runPgoCommand(options);
  if (options.Inputs.empty()) {
    llvm::errs() << "pllvm: no input files\n";
    return 1;
  }
  if (options.Inputs.size() != 1) {
    llvm::errs()
        << "pllvm: exactly one input file is supported per invocation\n";
    return 1;
  }
  return compileProgram(options, options.Inputs[0]);
}

} // namespace pllvm::driver
