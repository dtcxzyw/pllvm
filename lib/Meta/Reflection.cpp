// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/Reflection.h"

#include "llvm/ADT/StringMap.h"

namespace pllvm::meta {

namespace {

constexpr MetaParamKind Type = MetaParamKind::Type;

constexpr MetaParamKind Integer = MetaParamKind::Integer;

constexpr MetaParamKind String = MetaParamKind::String;

constexpr MetaReturnKind Bool = MetaReturnKind::Bool;

constexpr MetaReturnKind Int = MetaReturnKind::Integer;

const MetaParamKind TypeParam[] = {Type};

const MetaParamKind TypeIntegerParams[] = {Type, Integer};

const MetaParamKind TypeStringIntegerParams[] = {Type, String, Integer};

const MetaFunction Functions[] = {
    {"pllvm.meta.size_is", Bool, TypeIntegerParams},
    {"pllvm.meta.size_le", Bool, TypeIntegerParams},
    {"pllvm.meta.size_ge", Bool, TypeIntegerParams},
    {"pllvm.meta.align_is", Bool, TypeIntegerParams},
    {"pllvm.meta.align_le", Bool, TypeIntegerParams},
    {"pllvm.meta.align_ge", Bool, TypeIntegerParams},
    {"pllvm.meta.type_is_void", Bool, TypeParam},
    {"pllvm.meta.type_is_integer", Bool, TypeParam},
    {"pllvm.meta.type_is_float", Bool, TypeParam},
    {"pllvm.meta.type_is_pointer", Bool, TypeParam},
    {"pllvm.meta.type_is_array", Bool, TypeParam},
    {"pllvm.meta.type_is_vector", Bool, TypeParam},
    {"pllvm.meta.type_is_struct", Bool, TypeParam},
    {"pllvm.meta.type_is_function", Bool, TypeParam},
    {"pllvm.meta.field_index_is", Bool, TypeStringIntegerParams},
    {"pllvm.meta.field_offset_is", Bool, TypeStringIntegerParams},
    {"pllvm.meta.type_size", Int, TypeParam},
    {"pllvm.meta.type_align", Int, TypeParam},
};

} // namespace

llvm::ArrayRef<MetaFunction> getMetaFunctions() { return Functions; }

const MetaFunction *findMetaFunction(llvm::StringRef Name) {
  static const llvm::StringMap<const MetaFunction *> Index = [] {
    llvm::StringMap<const MetaFunction *> Map;
    for (const MetaFunction &Function : Functions)
      Map[Function.Name] = &Function;
    return Map;
  }();
  auto Found = Index.find(Name);
  return Found == Index.end() ? nullptr : Found->second;
}

} // namespace pllvm::meta
