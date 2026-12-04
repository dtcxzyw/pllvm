// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_CODEGEN_CIMPORTCACHE_H
#define PLLVM_LIB_CODEGEN_CIMPORTCACHE_H

#include "pllvm/CodeGen/CImport.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <string>
#include <utility>

namespace clang {
class ASTUnit;
} // namespace clang

namespace pllvm::codegen {

/// The resolved inputs and on-disk locations for one importC header set.
struct CImportHeaderSet {
  llvm::SmallVector<llvm::SmallString<256>, 0> Resolved;
  /// The source clang parses: the first header, or an umbrella naming the set.
  llvm::SmallString<256> ParsePath;
  llvm::SmallString<256> CachePath;
  llvm::SmallString<256> DependencyPath;
  llvm::SmallString<256> UmbrellaPath;
  /// The persistent umbrella changed and invalidated the cached PCH.
  bool UmbrellaRewritten = false;
};

/// Resolves an importC header set and owns the persistent PCH and dependency
/// cache entry for it. Callers parse the translation unit; this component
/// decides which file to parse, where the cache lives, and what dependencies
/// the entry was built from.
class CImportCache {
public:
  /// Persistent selects the importC PCH cache. Without it, prepare() always
  /// writes a transient umbrella input for a one-off parse, as the public
  /// header-set fingerprint needs.
  CImportCache(const CImportOptions &Options,
               llvm::ArrayRef<std::string> Headers, bool Persistent = true);
  ~CImportCache();

  CImportCache(const CImportCache &) = delete;
  CImportCache &operator=(const CImportCache &) = delete;

  /// Resolves the header names and prepares the parse input and cache paths.
  const CImportHeaderSet &prepare();

  /// Cache key for a prepared set; zero when caching is disabled.
  uint64_t key() const { return CacheKey; }

  /// Hashes every file clang loaded for the parsed unit.
  static llvm::SmallVector<std::pair<std::string, uint64_t>, 16>
  collectDependencies(clang::ASTUnit &Unit);

  /// Whether DependencyPath still names the current contents of every listed
  /// dependency.
  static bool dependenciesMatch(llvm::StringRef DependencyPath);

  /// Writes the dependency list for a parsed unit.
  static bool writeDependencyFile(clang::ASTUnit &Unit,
                                  llvm::StringRef DependencyPath);

private:
  std::string buildUmbrellaSource() const;
  uint64_t computeCacheKey() const;

  const CImportOptions &Options;
  llvm::SmallVector<std::string, 0> Headers;
  bool Persistent;
  CImportHeaderSet Set;
  uint64_t CacheKey = 0;
  bool RemoveUmbrella = false;
};

} // namespace pllvm::codegen

#endif // PLLVM_LIB_CODEGEN_CIMPORTCACHE_H
