// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_REFLECTION_H
#define PLLVM_META_REFLECTION_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"

namespace pllvm::meta {

/// The argument kind of a compiler-provided reflection helper.
enum class MetaParamKind : unsigned char { Type, Integer, String };

/// The result kind of a compiler-provided reflection helper.
enum class MetaReturnKind : unsigned char { Bool, Integer };

/// One reflection helper exposed by the compiler under `pllvm.meta`.
struct MetaFunction {
  llvm::StringRef Name;
  MetaReturnKind Return;
  llvm::ArrayRef<MetaParamKind> Params;
};

/// Returns the reflection helpers exposed by the compiler.
llvm::ArrayRef<MetaFunction> getMetaFunctions();

/// Finds a helper by its unqualified compiler name, such as
/// `pllvm.meta.size_is`.
const MetaFunction *findMetaFunction(llvm::StringRef Name);

} // namespace pllvm::meta

#endif // PLLVM_META_REFLECTION_H
