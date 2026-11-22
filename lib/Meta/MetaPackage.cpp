// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/MetaPackage.h"

#include "PlvmMetaSource.inc"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/raw_ostream.h"

namespace pllvm::meta {

namespace {

constexpr MetaParamKind Type = MetaParamKind::Type;
constexpr MetaParamKind Integer = MetaParamKind::Integer;
constexpr MetaReturnKind Bool = MetaReturnKind::Bool;
constexpr MetaReturnKind Int = MetaReturnKind::Integer;

const MetaParamKind TypeParam[] = {Type};
const MetaParamKind TypeIntegerParams[] = {Type, Integer};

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
    {"pllvm.meta.type_size", Int, TypeParam},
    {"pllvm.meta.type_align", Int, TypeParam},
};

llvm::StringRef paramKindName(MetaParamKind kind) {
  return kind == MetaParamKind::Type ? "type" : "integer";
}

llvm::StringRef returnKindName(MetaReturnKind kind) {
  return kind == MetaReturnKind::Bool ? "bool" : "integer";
}

void appendHelper(llvm::raw_string_ostream &os, const MetaFunction &function) {
  os << "helper " << function.Name << ' ' << returnKindName(function.Return);
  for (MetaParamKind kind : function.Params)
    os << ' ' << paramKindName(kind);
  os << '\n';
}

bool parseMetaParamKind(llvm::StringRef text, MetaParamKind &kind) {
  if (text == "type") {
    kind = MetaParamKind::Type;
    return true;
  }
  if (text == "integer") {
    kind = MetaParamKind::Integer;
    return true;
  }
  return false;
}

bool parseMetaReturnKind(llvm::StringRef text, MetaReturnKind &kind) {
  if (text == "bool") {
    kind = MetaReturnKind::Bool;
    return true;
  }
  if (text == "integer") {
    kind = MetaReturnKind::Integer;
    return true;
  }
  return false;
}

} // namespace

llvm::StringRef getMetaPackageSource() {
  return llvm::StringRef(reinterpret_cast<const char *>(PlvmMetaSourceData),
                         sizeof(PlvmMetaSourceData) - 1);
}

llvm::ArrayRef<MetaFunction> getMetaFunctions() { return Functions; }

const MetaFunction *findMetaFunction(llvm::StringRef name) {
  for (const MetaFunction &function : Functions)
    if (function.Name == name)
      return &function;
  return nullptr;
}

std::string generateMetaInterface(llvm::StringRef version,
                                  llvm::StringRef target,
                                  llvm::StringRef configuration) {
  std::string text;
  llvm::raw_string_ostream os(text);
  os << "pllvm-meta 1\n";
  os << "version " << version << '\n';
  os << "target " << target << '\n';
  os << "config " << configuration << '\n';
  uint64_t hash = 1469598103934665603ull;
  for (char c : getMetaPackageSource()) {
    hash ^= static_cast<unsigned char>(c);
    hash *= 1099511628211ull;
  }
  os << "source " << llvm::Twine::utohexstr(hash) << '\n';
  for (const MetaFunction &function : Functions)
    appendHelper(os, function);
  os.flush();
  return text;
}

bool validateMetaInterface(llvm::StringRef text, llvm::StringRef version,
                           llvm::StringRef target,
                           llvm::StringRef configuration, std::string &error) {
  llvm::SmallVector<llvm::StringRef, 32> lines;
  text.split(lines, '\n', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
  if (lines.empty() || lines[0] != "pllvm-meta 1") {
    error = "unsupported meta interface header";
    return false;
  }
  if (lines.size() < 5) {
    error = "truncated meta interface";
    return false;
  }
  if (lines[1] != ("version " + version).str() ||
      lines[2] != ("target " + target).str() ||
      lines[3] != ("config " + configuration).str()) {
    error = "meta interface does not match the current toolchain or target";
    return false;
  }
  uint64_t hash = 1469598103934665603ull;
  for (char c : getMetaPackageSource()) {
    hash ^= static_cast<unsigned char>(c);
    hash *= 1099511628211ull;
  }
  if (lines[4] != ("source " + llvm::Twine::utohexstr(hash)).str()) {
    error = "meta interface does not match the current package source";
    return false;
  }

  size_t helperIndex = 0;
  for (size_t i = 5; i != lines.size(); ++i) {
    llvm::SmallVector<llvm::StringRef, 4> fields;
    lines[i].split(fields, ' ', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    if (fields.size() < 3 || fields[0] != "helper") {
      error = "malformed meta interface helper";
      return false;
    }
    if (helperIndex >= getMetaFunctions().size()) {
      error = "meta interface has extra helpers";
      return false;
    }
    const MetaFunction &expected = getMetaFunctions()[helperIndex++];
    MetaReturnKind returnKind;
    if (fields[1] != expected.Name ||
        !parseMetaReturnKind(fields[2], returnKind) ||
        returnKind != expected.Return) {
      error = "meta interface helper does not match this compiler";
      return false;
    }
    if (fields.size() != expected.Params.size() + 3) {
      error = "meta interface helper arity does not match this compiler";
      return false;
    }
    for (size_t param = 0; param != expected.Params.size(); ++param) {
      MetaParamKind kind;
      if (!parseMetaParamKind(fields[3 + param], kind) ||
          kind != expected.Params[param]) {
        error = "meta interface parameter does not match this compiler";
        return false;
      }
    }
  }
  if (helperIndex != getMetaFunctions().size()) {
    error = "meta interface is missing helpers";
    return false;
  }
  return true;
}

} // namespace pllvm::meta
