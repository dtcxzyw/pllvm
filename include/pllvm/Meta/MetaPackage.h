// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_METAPACKAGE_H
#define PLLVM_META_METAPACKAGE_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"

#include <string>

namespace pllvm::meta {

/// The argument kind of a toolchain-provided meta helper.
enum class MetaParamKind : unsigned char { Type, Integer };

/// The result kind of a toolchain-provided meta helper.
enum class MetaReturnKind : unsigned char { Bool, Integer };

/// One helper exported by the toolchain-provided `pllvm.meta` package.
struct MetaFunction {
  llvm::StringRef Name;
  MetaReturnKind Return;
  llvm::ArrayRef<MetaParamKind> Params;
};

/// Returns the pllvm source of the toolchain-provided `pllvm.meta` module.
llvm::StringRef getMetaPackageSource();

/// Returns the helpers exported by `pllvm.meta`.
llvm::ArrayRef<MetaFunction> getMetaFunctions();

/// Finds a helper by its unqualified compiler name, such as
/// `pllvm.meta.size_is`.
const MetaFunction *findMetaFunction(llvm::StringRef name);

/// Builds the cached textual interface for the meta package.
std::string generateMetaInterface(llvm::StringRef version,
                                  llvm::StringRef target,
                                  llvm::StringRef configuration);

/// Checks a cached interface against the current package and build settings.
bool validateMetaInterface(llvm::StringRef text, llvm::StringRef version,
                           llvm::StringRef target,
                           llvm::StringRef configuration, std::string &error);

} // namespace pllvm::meta

#endif // PLLVM_META_METAPACKAGE_H
