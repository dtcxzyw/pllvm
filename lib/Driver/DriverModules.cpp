// SPDX-License-Identifier: Apache-2.0
#include "DriverInternal.h"

#include "../IR/TestHarness.h"

#include "pllvm/CodeGen/CImport.h"
#include "pllvm/CodeGen/CodeGen.h"
#include "pllvm/Driver/Library.h"
#include "pllvm/IR/IR.h"
#include "pllvm/Parse/Conditional.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Macros.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Sema/Sema.h"
#include "pllvm/Support/Color.h"
#include "pllvm/Support/Demangle.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/IPO/SampleProfile.h"
#include "llvm/Transforms/Instrumentation/InstrProfiling.h"
#include "llvm/Transforms/Instrumentation/PGOInstrumentation.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace pllvm::driver {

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

static bool isModuleSegment(llvm::StringRef Segment) {
  return !Segment.empty() && llvm::all_of(Segment, [](char C) {
    return llvm::isAlnum(C) || C == '_' || C == '-';
  });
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

static std::string findExistingFile(llvm::StringRef Candidate) {
  if (llvm::sys::fs::exists(Candidate))
    return Candidate.str();
  return {};
}

ModuleResolver::ModuleResolver(const pllvm::Options &Options)
    : Options(Options) {
  for (const std::string &Mapping : Options.Packages) {
    size_t Equals = Mapping.find('=');
    if (Equals == std::string::npos)
      continue;
    llvm::StringRef Name = llvm::StringRef(Mapping).take_front(Equals);
    PackageRoot Root;
    Root.Path = llvm::StringRef(Mapping).drop_front(Equals + 1);
    Packages[Name].push_back(std::move(Root));
  }
  for (const std::string &Mapping : Options.ModuleRoots) {
    size_t Equals = Mapping.find('=');
    if (Equals == std::string::npos)
      continue;
    llvm::StringRef Name = llvm::StringRef(Mapping).take_front(Equals);
    PackageRoot Root;
    Root.Path = llvm::StringRef(Mapping).drop_front(Equals + 1);
    ModuleRoots[Name].push_back(std::move(Root));
  }
}

const ResolvedSource &ModuleResolver::resolveSource(llvm::StringRef Path) {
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

bool ModuleResolver::isMappedPackage(llvm::StringRef Name) const {
  return Packages.contains(Name);
}

llvm::StringRef
ModuleResolver::packageNameFor(llvm::StringRef ModulePath,
                               llvm::StringRef Canonical) const {
  if (library::isLibraryModule(ModulePath))
    return ModulePath.split('.').first;
  if (ModulePath.contains('.'))
    return ModulePath.split('.').first;
  if (!Options.ModulePath.empty() && Options.ModulePath == ModulePath)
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

std::string ModuleResolver::modulePathForFile(llvm::StringRef RootName,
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
ModuleResolver::resolveImport(llvm::StringRef Importer,
                              llvm::StringRef ModulePath,
                              llvm::StringRef LocalPath) const {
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

  // The toolchain library is not backed by a search path. Its module path is
  // also the canonical source identity.
  if (library::isLibraryModule(ModulePath))
    return Finish(ModulePath);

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
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return FinishRoot(Result, Name, RootPath);
      Candidate = RootPath;
      llvm::sys::path::append(Candidate, Relative);
      llvm::sys::path::replace_extension(Candidate, ".plli");
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return FinishRoot(Result, Name, RootPath);
      if (!LocalHasDot) {
        for (llvm::StringRef RootFile : {"lib.pll", "root.pll", "lib.plli"}) {
          Candidate = RootPath;
          llvm::sys::path::append(Candidate, RootFile);
          if (std::string Result = findExistingFile(Candidate); !Result.empty())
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
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return Finish(Result);
      Candidate = Root;
      llvm::sys::path::append(Candidate, Relative);
      llvm::sys::path::replace_extension(Candidate, ".pll");
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return Finish(Result);
      if (!ModuleHasDot) {
        Candidate = Root;
        llvm::sys::path::append(Candidate, "src");
        llvm::sys::path::append(Candidate, "lib.pll");
        if (std::string Result = findExistingFile(Candidate); !Result.empty())
          return Finish(Result);
        Candidate = Root;
        llvm::sys::path::append(Candidate, "src");
        llvm::sys::path::append(Candidate, "root.pll");
        if (std::string Result = findExistingFile(Candidate); !Result.empty())
          return Finish(Result);
        Candidate = Root;
        llvm::sys::path::append(Candidate, "lib.plli");
        if (std::string Result = findExistingFile(Candidate); !Result.empty())
          return Finish(Result);
      }
      Candidate = Root;
      llvm::sys::path::append(Candidate, "src");
      llvm::sys::path::append(Candidate, Relative);
      llvm::sys::path::replace_extension(Candidate, ".plli");
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return Finish(Result);
    }

  // Search paths.
  for (const std::string &Path : llvm::concat<const std::string>(
           Options.SearchPaths, Options.SystemSearchPaths)) {
    llvm::StringRef Directory = Path;
    llvm::SmallString<256> Candidate(Directory);
    llvm::sys::path::append(Candidate, Relative);
    llvm::sys::path::replace_extension(Candidate, ".pll");
    if (std::string Result = findExistingFile(Candidate); !Result.empty())
      return Finish(Result);
    // A dot-free local path resolves to the same file through Relative and
    // Last, so only probe the Last spelling when it differs.
    if (Relative != Last) {
      Candidate = Directory;
      llvm::sys::path::append(Candidate, Last);
      llvm::sys::path::replace_extension(Candidate, ".pll");
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return Finish(Result);
    }
    Candidate = Directory;
    llvm::sys::path::append(Candidate, Last);
    llvm::sys::path::replace_extension(Candidate, ".plli");
    if (std::string Result = findExistingFile(Candidate); !Result.empty())
      return Finish(Result);
    if (!ModuleHasDot) {
      Candidate = Directory;
      llvm::sys::path::append(Candidate, "lib.pll");
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return Finish(Result);
      Candidate = Directory;
      llvm::sys::path::append(Candidate, "lib.plli");
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return Finish(Result);
    }
  }

  // Relative to the importer.
  llvm::SmallString<256> Candidate(ImporterDir);
  llvm::sys::path::append(Candidate, Last);
  llvm::sys::path::replace_extension(Candidate, ".pll");
  if (std::string Result = findExistingFile(Candidate); !Result.empty())
    return Finish(Result);
  if (Relative != Last) {
    Candidate = ImporterDir;
    llvm::sys::path::append(Candidate, Relative);
    llvm::sys::path::replace_extension(Candidate, ".pll");
    if (std::string Result = findExistingFile(Candidate); !Result.empty())
      return Finish(Result);
  }
  return {};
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

ModuleCompiler::ModuleCompiler(const pllvm::Options &Options,
                               pllvm::SourceManager &SourceManager,
                               pllvm::DiagnosticEngine &Diagnostics,
                               const TargetConfiguration &Target,
                               std::string DataLayout, std::string OutputPath,
                               bool LinkMode)
    : Options(Options), SourceManager(SourceManager), Diagnostics(Diagnostics),
      Target(Target), DataLayout(std::move(DataLayout)),
      OutputPath(std::move(OutputPath)), LinkMode(LinkMode), Resolver(Options),
      Cache(Options, Target.triple(), this->DataLayout) {}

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

/// The package-qualified form of one import and, when requested, its
/// resolution. A reused probe already resolved the import, so its caller only
/// needs the qualified path.
struct QualifiedImport {
  std::string FullPath;
  ImportResolution Resolved;
};

} // namespace

static QualifiedImport qualifyImport(const ModuleResolver &Resolver,
                                     llvm::StringRef Importer,
                                     llvm::StringRef CurrentPackage,
                                     llvm::StringRef Path, bool Resolve) {
  QualifiedImport Result;
  Result.FullPath = Path.str();
  std::string LocalPath = Result.FullPath;
  if (library::isLibraryModule(Path)) {
    // Absolute imports of the toolchain library do not belong to the importing
    // package.
  } else if (Path.contains('.')) {
    llvm::StringRef Prefix = Path.split('.').first;
    if (Resolver.isMappedPackage(Prefix) || Prefix == CurrentPackage)
      LocalPath = Path.drop_front(Prefix.size() + 1).str();
    else if (!CurrentPackage.empty())
      Result.FullPath = (llvm::Twine(CurrentPackage) + "." + Path).str();
  } else if (!CurrentPackage.empty() && !Resolver.isMappedPackage(Path)) {
    Result.FullPath = (llvm::Twine(CurrentPackage) + "." + Path).str();
  }
  if (!Resolve)
    return Result;
  Result.Resolved =
      Resolver.resolveImport(Importer, Result.FullPath, LocalPath);
  if (Result.Resolved.Path.empty() && Result.Resolved.AmbiguousWith.empty() &&
      Result.FullPath != Path.str())
    Result.Resolved = Resolver.resolveImport(Importer, Path, Path);
  return Result;
}

ModuleUnit *ModuleCompiler::compile(llvm::StringRef Path,
                                    llvm::StringRef ModulePath, bool AllowCache,
                                    bool InterfaceOnly) {
  // The first module compiled by an invocation is the root of the module
  // graph. Only the root emits the test registry so the registry symbols are
  // defined once even when imported modules also contain tests.
  bool IsRoot = Units.empty() && ByPath.empty();
  // Cached objects are produced once and reused without running a compiler, so
  // they cannot reproduce the remarks requested for this invocation.
  if (wantsOptimizationRemarks(Options))
    AllowCache = false;
  bool Bundled = library::isLibraryModule(Path);
  std::string Canonical;
  std::string InterfacePath;
  if (Bundled) {
    Canonical = Path.str();
  } else {
    const ResolvedSource &Resolved = Resolver.resolveSource(Path);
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
    if (!semir::interfaceIsCompatible(Text, ModulePath, Target.triple(),
                                      DataLayout, Cache.configuration(),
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
    Unit.ModulePath = ModulePath.str();
    Unit.Interface = std::move(*InterfaceOrErr);
    Unit.Interface->ModulePath = Unit.ModulePath;
    Unit.FromInterface = true;
    Unit.CacheHash = Unit.Interface->CacheHash;
    Unit.CompileTimeExports = buildCachedMetaExports(
        Unit, *Unit.Interface, SourceManager, Diagnostics);
    Unit.InProgress = false;
    ModuleUnit *UnitPtr = UnitOwned.get();
    Units.push_back(std::move(UnitOwned));
    ByPath[Canonical] = UnitPtr;
    return UnitPtr;
  }
  std::string PathError;
  if (!validateModulePath(ModulePathText, PathError)) {
    Diagnostics.report(DiagnosticID::err_invalid_module_path, SourceLocation(),
                       {ModulePathText + " (" + PathError + ")"});
    return nullptr;
  }
  if (!Bundled) {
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
  Unit.ModulePath = ModulePath.str();
  Unit.InProgress = true;
  Units.push_back(std::move(UnitOwned));
  ByPath[Canonical] = &Unit;

  llvm::StringRef Source;
  FileID File;
  std::string DisplayPath;
  if (Bundled) {
    if (!library::lookupLibrarySource(Path, Source, DisplayPath)) {
      Diagnostics.report(DiagnosticID::err_unknown_library_module,
                         SourceLocation(), {Path.str()});
      return nullptr;
    }
    File = SourceManager.addBuffer(DisplayPath, Source);
  } else {
    auto FileOrErr = SourceManager.addFile(Canonical);
    if (!FileOrErr) {
      reportError() << llvm::toString(FileOrErr.takeError()) << '\n';
      return nullptr;
    }
    File = *FileOrErr;
    Source = SourceManager.getBuffer(File);
  }
  // Hash the source already loaded into the source manager instead of reading
  // the file a second time.
  uint64_t CacheSourceHash = llvm::hash_value(Source);
  TokenizedBuffer Tokens = Lexer::tokenize(SourceManager, File, Diagnostics);
  Tokens = pruneConditionalTokens(std::move(Tokens), Target.moduleConfig(),
                                  Diagnostics);
  bool CacheDependencies = !Options.EmitLLVM && !Options.EmitLLVMText &&
                           !Options.EmitAsm && !Options.EmitObj &&
                           !Options.Compile && Options.LTO.empty();
  // Interface-only builds have no object to cache, so their interface cache
  // does not depend on whether the command produces dependency objects.
  bool CacheInterfaces = CacheDependencies || !LinkMode;
  llvm::SmallVector<MacroSource, 0> LocalMacroSources =
      collectMacroSources(Tokens);
  llvm::SmallVector<MacroSource, 0> ImportedMacroSources;
  llvm::SmallVector<ImportSpec, 0> ProbeImports;
  llvm::SmallVector<SourceLocation, 0> ProbePlacementWarnings;
  std::optional<ExpandedTokens> ExpandedHolder;
  std::unique_ptr<ParsedFile> ProbeStorage;
  bool ReuseProbe = false;
  bool Relexed = false;
  llvm::StringRef CurrentPackage =
      Resolver.packageNameFor(ModulePathText, Canonical);
  {
    TokenizedBuffer ProbeTokens = Tokens;
    DiagnosticEngine ProbeDiagnostics(SourceManager);
    ParsedFile Probe = Parser::parseTokens(
        SourceManager, std::move(ProbeTokens), ProbeDiagnostics);
    ProbeImports = collectImports(Probe, false, &ProbePlacementWarnings);
    for (ImportSpec &Spec : ProbeImports) {
      QualifiedImport Qualified =
          qualifyImport(Resolver, Canonical, CurrentPackage, Spec.Path,
                        /*Resolve=*/true);
      const ImportResolution &Resolved = Qualified.Resolved;
      Spec.ResolvedPath = Resolved.Path;
      Spec.ResolvedModulePath = Resolved.ModulePath;
      Spec.AmbiguousWith = Resolved.AmbiguousWith;
      if (Spec.ResolvedPath.empty() || !Spec.AmbiguousWith.empty())
        continue;
      std::string ResolvedModulePath = Spec.ResolvedModulePath.empty()
                                           ? Qualified.FullPath
                                           : Spec.ResolvedModulePath;
      ModuleUnit *Dependency = compile(Spec.ResolvedPath, ResolvedModulePath,
                                       CacheInterfaces, !LinkMode);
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
      std::string Combined = SourceManager.getBuffer(File).str();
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
      FileID CombinedFile =
          SourceManager.addBuffer(SourceManager.getDisplayName(File), Combined);
      Tokens = Lexer::tokenize(SourceManager, CombinedFile, Diagnostics);
      Relexed = true;
    }
    ExpandedHolder = expandHygienicMacros(std::move(Tokens), Diagnostics,
                                          Origins, DataLayout);
    // The probe parse is discarded when it produced diagnostics; the final
    // parse must report them. Otherwise it is a valid parse of the same token
    // stream whenever expansion left the stream untouched.
    ReuseProbe = ProbeDiagnostics.getDiagnostics().empty();
    ProbeStorage = std::make_unique<ParsedFile>(std::move(Probe));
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
        Parser::parseTokens(SourceManager, std::move(Expanded.Tokens),
                            Diagnostics, Expanded.Insertions));
  if (Diagnostics.hasErrors())
    return nullptr;
  Unit.Parsed = std::move(Parsed);

  if (Cache.enabled()) {
    llvm::SmallVector<CHeaderSet, 2> CHeaderSets;
    collectImportCHeaders(*Unit.Parsed, CHeaderSets);
    if (!CHeaderSets.empty()) {
      codegen::CImportOptions COptions;
      COptions.TargetTriple = Target.triple();
      llvm::SmallString<256> CSourcePath(Bundled ? DisplayPath : Canonical);
      llvm::sys::path::remove_filename(CSourcePath);
      COptions.SourceDirectory = CSourcePath.str().str();
      COptions.IncludePaths.reserve(Options.SearchPaths.size() +
                                    Options.CIncludePaths.size());
      COptions.IncludePaths.assign(Options.SearchPaths.begin(),
                                   Options.SearchPaths.end());
      COptions.IncludePaths.append(Options.CIncludePaths.begin(),
                                   Options.CIncludePaths.end());
      COptions.SystemIncludePaths.assign(Options.SystemSearchPaths.begin(),
                                         Options.SystemSearchPaths.end());
      COptions.Defines.assign(Options.CDefines.begin(), Options.CDefines.end());
      COptions.Standard = Options.CStandard;
      COptions.DeploymentTarget = Options.DeploymentTarget;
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
    QualifiedImport Qualified =
        qualifyImport(Resolver, Canonical, CurrentPackage, Spec.Path,
                      /*Resolve=*/!ReusedParse);
    ImportResolution Resolved;
    if (ReusedParse) {
      Resolved.Path = Spec.ResolvedPath;
      Resolved.ModulePath = Spec.ResolvedModulePath;
      Resolved.AmbiguousWith = Spec.AmbiguousWith;
    } else {
      Resolved = std::move(Qualified.Resolved);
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
        Resolved.ModulePath.empty() ? Qualified.FullPath : Resolved.ModulePath;
    ModuleUnit *Dependency =
        compile(Resolved.Path, ResolvedModulePath, CacheInterfaces, !LinkMode);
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
  if (AllowCache) {
    if (auto Cached = Cache.loadInterface(Canonical, ModulePathText,
                                          Unit.CacheHash, InterfaceOnly)) {
      Unit.Interface = std::move(Cached->Module);
      Unit.FromInterface = true;
      Unit.CacheHash = Unit.Interface->CacheHash;
      Unit.CompileTimeExports = buildCachedMetaExports(
          Unit, *Unit.Interface, SourceManager, Diagnostics);
      Unit.ObjectPath = std::move(Cached->ObjectPath);
      Unit.InProgress = false;
      if (Options.Verbose)
        reportVerbose() << "cache hit for " << Canonical << "\n";
      return &Unit;
    }
  }

  SemaOptions SemaOptions;
  SemaOptions.TargetTriple = Target.triple();
  SemaOptions.DataLayout = DataLayout;
  SemaOptions.TargetCPU = Options.TargetCPU;
  SemaOptions.TargetFeatures = Target.expandedFeatures();
  SemaOptions.TuneCPU = Options.TuneCPU;
  SemaOptions.OptLevel = Options.OptLevel;
  SemaOptions.ModulePath = ModulePath.str();
  llvm::SmallString<256> SourcePath(Bundled ? DisplayPath : Canonical);
  llvm::sys::path::remove_filename(SourcePath);
  SemaOptions.SourceDirectory = SourcePath.str().str();
  SemaOptions.SourceFilename = SourceManager.getDisplayName(File);
  SemaOptions.CIncludePaths.reserve(Options.SearchPaths.size() +
                                    Options.CIncludePaths.size());
  SemaOptions.CIncludePaths.assign(Options.SearchPaths.begin(),
                                   Options.SearchPaths.end());
  SemaOptions.CIncludePaths.append(Options.CIncludePaths.begin(),
                                   Options.CIncludePaths.end());
  SemaOptions.CSystemIncludePaths.assign(Options.SystemSearchPaths.begin(),
                                         Options.SystemSearchPaths.end());
  SemaOptions.CDefines.assign(Options.CDefines.begin(), Options.CDefines.end());
  SemaOptions.CStandard = Options.CStandard;
  SemaOptions.CCacheDir = Options.CacheDir;
  SemaOptions.Verbose = Options.Verbose;
  SemaOptions.Config.append(Options.CFG.begin(), Options.CFG.end());
  if (Options.Freestanding)
    SemaOptions.Config.push_back("freestanding");
  else if (llvm::Triple(Target.triple()).getOS() != llvm::Triple::UnknownOS)
    SemaOptions.Config.push_back("hosted");
  SemaOptions.DefaultNounwind = Options.DefaultNounwind;
  SemaOptions.DefaultNoundef = Options.DefaultNoundef;
  SemaOptions.TemplateInstantiationDepth = Options.TemplateDepth;
  SemaOptions.ImportedModules = std::move(Interfaces);

  Sema Sema(SourceManager, *Unit.Parsed, Diagnostics, SemaOptions);
  auto SemaResult = Sema.run();
  if (!SemaResult) {
    llvm::consumeError(SemaResult.takeError());
    return nullptr;
  }
  Unit.Interface = std::make_unique<semir::Module>(std::move(*SemaResult));
  Unit.Interface->ModulePath = ModulePathText;
  Unit.Interface->TargetTriple = Target.triple();
  Unit.Interface->DataLayout = DataLayout;
  Unit.Interface->Configuration = Cache.configuration();
  Unit.Interface->CacheHash = Unit.CacheHash;
  Unit.CompileTimeExports = Sema.takeMetaExports();
  for (const MacroSource &Source : LocalMacroSources) {
    semir::MetaItem Item;
    Item.Name = Unit.Interface->Names.add(Source.Name);
    Item.Kind = semir::MetaItemKind::Macro;
    Item.Text = Source.Text;
    Item.Origin = SourceManager.getDisplayName(File);
    Item.OriginLine = Source.Line;
    Unit.Interface->MetaItems.push_back(std::move(Item));
  }
  if (InterfaceOnly) {
    if (AllowCache)
      Cache.writeInterface(*Unit.Interface, Unit.ModulePath, Canonical,
                           Unit.CacheHash);
    Unit.InProgress = false;
    return &Unit;
  }

  LoweringOptions LoweringOptions;
  LoweringOptions.TargetTriple = Target.triple();
  LoweringOptions.DataLayout = DataLayout;
  LoweringOptions.ModuleName = ModulePath.str();
  LoweringOptions.SourceFilename = Bundled ? DisplayPath : Canonical;
  LoweringOptions.TargetCPU = Options.TargetCPU;
  LoweringOptions.TargetFeatures = Options.TargetFeatures;
  LoweringOptions.TuneCPU = Options.TuneCPU;
  LoweringOptions.DebugInfo = Options.DebugInfo;
  LoweringOptions.DebugLineTablesOnly = Options.DebugLineTablesOnly;
  LoweringOptions.DebugPubnames = Options.DebugPubnames;
  LoweringOptions.DebugCodeView =
      Options.DebugCodeView || debugUsesCodeView(Options);
  LoweringOptions.SplitDwarf = Options.SplitDwarf;
  LoweringOptions.DebugCompilationDir = Options.DebugCompilationDir;
  if (Options.SplitDwarf) {
    llvm::SmallString<256> DwoPath;
    if (AllowCache && Cache.enabled()) {
      DwoPath = Cache.path(Canonical, ModulePathText, ".o", Unit.CacheHash);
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
  if (!Options.DwarfVersion.empty())
    LoweringOptions.DwarfVersion = Target.dwarfVersion();
  LoweringOptions.DefaultNounwind = Options.DefaultNounwind;
  LoweringOptions.DefaultNoundef = Options.DefaultNoundef;
  if (!Options.DefaultFastMath.empty())
    LoweringOptions.DefaultFastMathFlags = Target.defaultFastMathFlags();
  LoweringOptions.Diagnostics = &Diagnostics;
  LoweringOptions.Sources = &SourceManager;
  if (!Options.EmitIROnErrorPath.empty())
    LoweringOptions.EmitIROnError = Options.EmitIROnErrorPath;
  else if (Options.KeepIR)
    LoweringOptions.EmitIROnError = OutputPath + ".ll";
  auto ModuleOrErr = lowerToLLVM(*Unit.Interface, Context, LoweringOptions);
  if (!ModuleOrErr) {
    llvm::Error Error = ModuleOrErr.takeError();
    if (!Diagnostics.hasErrors())
      reportError() << llvm::toString(std::move(Error)) << '\n';
    else
      llvm::consumeError(std::move(Error));
    return nullptr;
  }
  Unit.LLVM = std::move(*ModuleOrErr);
  codegen::applyTargetAttributes(*Unit.LLVM, makeTargetSettings(Options));
  if (Options.Test && IsRoot) {
    if (llvm::Error Error = emitTestRegistry(*Unit.Interface, *Unit.LLVM)) {
      reportError() << llvm::toString(std::move(Error)) << '\n';
      return nullptr;
    }
  }

  // For IR outputs the frontend applies PGO passes so the emitted IR carries
  // profile metadata. Object, assembly, and executable outputs leave PGO to
  // the clang driver, avoiding double instrumentation/use.
  const bool FrontendPgo = Options.EmitLLVM || Options.EmitLLVMText;
  if (FrontendPgo && (Options.PgoGenerate || !Options.PgoUse.empty() ||
                      !Options.PgoSample.empty())) {
    llvm::LoopAnalysisManager LoopAnalyses;
    llvm::FunctionAnalysisManager FunctionAnalyses;
    llvm::CGSCCAnalysisManager CgsccAnalyses;
    llvm::ModuleAnalysisManager ModuleAnalyses;
#if LLVM_VERSION_MAJOR >= 24
    llvm::PassBuilder PassBuilder(Context);
#else
    llvm::PassBuilder PassBuilder;
#endif
    PassBuilder.registerModuleAnalyses(ModuleAnalyses);
    PassBuilder.registerCGSCCAnalyses(CgsccAnalyses);
    PassBuilder.registerFunctionAnalyses(FunctionAnalyses);
    PassBuilder.registerLoopAnalyses(LoopAnalyses);
    PassBuilder.crossRegisterProxies(LoopAnalyses, FunctionAnalyses,
                                     CgsccAnalyses, ModuleAnalyses);
    llvm::ModulePassManager PassManager;
    if (Options.PgoGenerate) {
      PassManager.addPass(llvm::PGOInstrumentationGen(
          Options.PgoContextSensitive ? llvm::PGOInstrumentationType::CSFDO
                                      : llvm::PGOInstrumentationType::FDO));
      PassManager.addPass(llvm::InstrProfilingLoweringPass());
    }
    if (!Options.PgoUse.empty())
      PassManager.addPass(llvm::PGOInstrumentationUse(
          Options.PgoUse, "", Options.PgoContextSensitive));
    if (!Options.PgoSample.empty()) {
      for (llvm::Function &Function : *Unit.LLVM)
        if (!Function.isDeclaration())
          Function.addFnAttr("use-sample-profile");
      PassManager.addPass(llvm::SampleProfileLoaderPass(Options.PgoSample));
    }
    PassManager.run(*Unit.LLVM, ModuleAnalyses);
  }
  if (AllowCache && Cache.enabled()) {
    Cache.writeInterface(*Unit.Interface, Unit.ModulePath, Canonical,
                         Unit.CacheHash);
    llvm::SmallString<256> ObjectPath =
        Cache.path(Canonical, ModulePathText, ".o", Unit.CacheHash);
    codegen::EmissionSettings Settings = makeEmissionSettings(Options);
    applyOutputKind(Settings, Options, codegen::OutputKind::Object);
    Settings.StripDebugInfo = false;
    if (llvm::Error Error =
            codegen::writeModule(*Unit.LLVM, ObjectPath, Settings)) {
      llvm::consumeError(std::move(Error));
    } else {
      Unit.ObjectPath = ObjectPath.str().str();
    }
  }
  Unit.InProgress = false;
  return &Unit;
}

std::string resolveInterfaceModule(llvm::StringRef Module,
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
    if (Relative.empty()) {
      if (Root.ends_with(".plli"))
        if (std::string Result = findExistingFile(Root); !Result.empty())
          return Result;
      llvm::SmallString<256> Candidate(Root);
      llvm::sys::path::append(Candidate, "lib.plli");
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return Result;
      Candidate = Root;
      llvm::sys::path::append(Candidate, "src");
      llvm::sys::path::append(Candidate, "lib.plli");
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return Result;
      Candidate = Root;
      llvm::sys::path::append(Candidate, "root.plli");
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return Result;
    } else {
      llvm::SmallString<128> Path(Relative);
      for (char &C : Path)
        if (C == '.')
          C = '/';
      llvm::SmallString<256> Candidate(Root);
      llvm::sys::path::append(Candidate, "src", Path);
      llvm::sys::path::replace_extension(Candidate, ".plli");
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return Result;
      Candidate = Root;
      llvm::sys::path::append(Candidate, Path);
      llvm::sys::path::replace_extension(Candidate, ".plli");
      if (std::string Result = findExistingFile(Candidate); !Result.empty())
        return Result;
    }
  }
  return {};
}

} // namespace pllvm::driver
