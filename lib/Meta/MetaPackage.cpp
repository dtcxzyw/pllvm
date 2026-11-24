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

} // namespace

static llvm::StringRef paramKindName(MetaParamKind Kind) {
  return Kind == MetaParamKind::Type ? "type" : "integer";
}

static llvm::StringRef returnKindName(MetaReturnKind Kind) {
  return Kind == MetaReturnKind::Bool ? "bool" : "integer";
}

static void appendHelper(llvm::raw_string_ostream &Os,
                         const MetaFunction &Function) {
  Os << "helper " << Function.Name << ' ' << returnKindName(Function.Return);
  for (MetaParamKind Kind : Function.Params)
    Os << ' ' << paramKindName(Kind);
  Os << '\n';
}

static bool parseMetaParamKind(llvm::StringRef Text, MetaParamKind &Kind) {
  if (Text == "type") {
    Kind = MetaParamKind::Type;
    return true;
  }
  if (Text == "integer") {
    Kind = MetaParamKind::Integer;
    return true;
  }
  return false;
}

static bool parseMetaReturnKind(llvm::StringRef Text, MetaReturnKind &Kind) {
  if (Text == "bool") {
    Kind = MetaReturnKind::Bool;
    return true;
  }
  if (Text == "integer") {
    Kind = MetaReturnKind::Integer;
    return true;
  }
  return false;
}

llvm::StringRef getMetaPackageSource() {
  return llvm::StringRef(reinterpret_cast<const char *>(PlvmMetaSourceData),
                         sizeof(PlvmMetaSourceData) - 1);
}

llvm::ArrayRef<MetaFunction> getMetaFunctions() { return Functions; }

const MetaFunction *findMetaFunction(llvm::StringRef Name) {
  for (const MetaFunction &Function : Functions)
    if (Function.Name == Name)
      return &Function;
  return nullptr;
}

std::string generateMetaInterface(llvm::StringRef Version,
                                  llvm::StringRef Target,
                                  llvm::StringRef Configuration) {
  std::string Text;
  llvm::raw_string_ostream Os(Text);
  Os << "pllvm-meta 1\n";
  Os << "version " << Version << '\n';
  Os << "target " << Target << '\n';
  Os << "config " << Configuration << '\n';
  uint64_t Hash = 1469598103934665603ull;
  for (char C : getMetaPackageSource()) {
    Hash ^= static_cast<unsigned char>(C);
    Hash *= 1099511628211ull;
  }
  Os << "source " << llvm::Twine::utohexstr(Hash) << '\n';
  for (const MetaFunction &Function : Functions)
    appendHelper(Os, Function);
  Os.flush();
  return Text;
}

bool validateMetaInterface(llvm::StringRef Text, llvm::StringRef Version,
                           llvm::StringRef Target,
                           llvm::StringRef Configuration, std::string &Error) {
  llvm::SmallVector<llvm::StringRef, 32> Lines;
  Text.split(Lines, '\n', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
  if (Lines.empty() || Lines[0] != "pllvm-meta 1") {
    Error = "unsupported meta interface header";
    return false;
  }
  if (Lines.size() < 5) {
    Error = "truncated meta interface";
    return false;
  }
  if (Lines[1] != ("version " + Version).str() ||
      Lines[2] != ("target " + Target).str() ||
      Lines[3] != ("config " + Configuration).str()) {
    Error = "meta interface does not match the current toolchain or target";
    return false;
  }
  uint64_t Hash = 1469598103934665603ull;
  for (char C : getMetaPackageSource()) {
    Hash ^= static_cast<unsigned char>(C);
    Hash *= 1099511628211ull;
  }
  if (Lines[4] != ("source " + llvm::Twine::utohexstr(Hash)).str()) {
    Error = "meta interface does not match the current package source";
    return false;
  }

  size_t HelperIndex = 0;
  for (size_t I = 5; I != Lines.size(); ++I) {
    llvm::SmallVector<llvm::StringRef, 4> Fields;
    Lines[I].split(Fields, ' ', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    if (Fields.size() < 3 || Fields[0] != "helper") {
      Error = "malformed meta interface helper";
      return false;
    }
    if (HelperIndex >= getMetaFunctions().size()) {
      Error = "meta interface has extra helpers";
      return false;
    }
    const MetaFunction &Expected = getMetaFunctions()[HelperIndex++];
    MetaReturnKind ReturnKind;
    if (Fields[1] != Expected.Name ||
        !parseMetaReturnKind(Fields[2], ReturnKind) ||
        ReturnKind != Expected.Return) {
      Error = "meta interface helper does not match this compiler";
      return false;
    }
    if (Fields.size() != Expected.Params.size() + 3) {
      Error = "meta interface helper arity does not match this compiler";
      return false;
    }
    for (size_t Param = 0; Param != Expected.Params.size(); ++Param) {
      MetaParamKind Kind;
      if (!parseMetaParamKind(Fields[3 + Param], Kind) ||
          Kind != Expected.Params[Param]) {
        Error = "meta interface parameter does not match this compiler";
        return false;
      }
    }
  }
  if (HelperIndex != getMetaFunctions().size()) {
    Error = "meta interface is missing helpers";
    return false;
  }
  return true;
}

} // namespace pllvm::meta
