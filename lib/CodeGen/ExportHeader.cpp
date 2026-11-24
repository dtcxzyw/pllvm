// SPDX-License-Identifier: Apache-2.0
#include "pllvm/CodeGen/ExportHeader.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/Path.h"

#include <string>

namespace pllvm {

namespace {

struct CTypeState {
  std::string Declarations;
  llvm::DenseMap<uint32_t, std::string> Generated;
  unsigned Counter = 0;
};

std::string getCType(const semir::Module &module, semir::TypeId id,
                     CTypeState &state);

std::string getStructName(const semir::Module &module, const semir::Type &type,
                          CTypeState &state) {
  if (semir::NameId(static_cast<uint32_t>(type.Data2)).isValid()) {
    llvm::StringRef name =
        module.Names.get(semir::NameId(static_cast<uint32_t>(type.Data2)));
    auto cName = module.CTypeNames.find(name);
    if (cName != module.CTypeNames.end())
      return cName->second;
    if (!name.empty())
      return name.str();
  }
  return "__pllvm_struct_" + std::to_string(state.Counter++);
}

std::string getStructDefinition(const semir::Module &module, semir::TypeId id,
                                CTypeState &state, llvm::StringRef name) {
  auto generated = state.Generated.find(id.getRawEncoding());
  if (generated != state.Generated.end())
    return generated->second;
  state.Generated[id.getRawEncoding()] = name.str();
  llvm::ArrayRef<semir::TypeId> fields = module.Types.getTypeList(
      module.Types.get(id).Data0, module.Types.get(id).Data1);
  std::string fieldsText;
  for (size_t i = 0; i != fields.size(); ++i) {
    if (i)
      fieldsText += " ";
    fieldsText += getCType(module, fields[i], state);
    fieldsText += " f" + std::to_string(i) + ";";
  }
  bool packed = (module.Types.get(id).Flags & 1) != 0;
  if (packed)
    state.Declarations += "#pragma pack(push, 1)\n";
  state.Declarations += "typedef struct";
  if (!name.starts_with("__pllvm_struct_"))
    state.Declarations += " " + name.str();
  state.Declarations += " { " + fieldsText + " } " + name.str() + ";\n";
  if (packed)
    state.Declarations += "#pragma pack(pop)\n";
  return name.str();
}

std::string getCType(const semir::Module &module, semir::TypeId id,
                     CTypeState &state) {
  const semir::Type &type = module.Types.get(id);
  if (auto named = module.CTypeNamesByType.find(id.getRawEncoding());
      named != module.CTypeNamesByType.end())
    return named->second;
  if (type.Kind == semir::TypeKind::Struct &&
      semir::NameId(static_cast<uint32_t>(type.Data2)).isValid()) {
    llvm::StringRef llvmName =
        module.Names.get(semir::NameId(static_cast<uint32_t>(type.Data2)));
    auto cName = module.CTypeNames.find(llvmName);
    if (cName != module.CTypeNames.end())
      return cName->second;
  }
  switch (type.Kind) {
  case semir::TypeKind::Void:
    return "void";
  case semir::TypeKind::Integer:
    if (type.Data0 == 1)
      return "_Bool";
    if (type.Data0 == 8)
      return "int8_t";
    if (type.Data0 == 16)
      return "int16_t";
    if (type.Data0 == 32)
      return "int32_t";
    if (type.Data0 == 64)
      return "int64_t";
    return "__int128";
  case semir::TypeKind::Float:
    return type.Data0 == static_cast<unsigned>(semir::FloatKind::Float)
               ? "float"
               : "double";
  case semir::TypeKind::Pointer:
    return "void *";
  case semir::TypeKind::Array: {
    auto generated = state.Generated.find(id.getRawEncoding());
    if (generated != state.Generated.end())
      return generated->second;
    std::string name = "__pllvm_array_" + std::to_string(state.Counter++);
    state.Generated[id.getRawEncoding()] = name;
    std::string element = getCType(module, semir::TypeId(type.Data0), state);
    state.Declarations += "typedef " + element + " " + name + "[" +
                          std::to_string(type.Data1) + "];\n";
    return name;
  }
  case semir::TypeKind::Struct: {
    auto generated = state.Generated.find(id.getRawEncoding());
    if (generated != state.Generated.end())
      return generated->second;
    std::string name = getStructName(module, type, state);
    return getStructDefinition(module, id, state, name);
  }
  default:
    return "void *";
  }
}

} // namespace

llvm::Error writeCHeader(const semir::Module &module, llvm::raw_ostream &os,
                         llvm::StringRef headerName) {
  std::string guard = llvm::sys::path::stem(headerName).str();
  for (char &c : guard) {
    if (c >= 'a' && c <= 'z')
      c = static_cast<char>(c - 'a' + 'A');
    else if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
      c = '_';
  }
  guard += "_H";
  CTypeState state;
  std::string declarations;
  for (const semir::Function &function : module.Functions) {
    if (!function.HasCExport)
      continue;
    const semir::Type &functionType = module.Types.get(function.Type);
    semir::TypeId returnType(functionType.Data0);
    llvm::ArrayRef<semir::TypeId> params =
        module.Types.getTypeList(functionType.Data1, functionType.Data2);
    llvm::StringRef exportName = function.CExportName.isValid()
                                     ? module.Names.get(function.CExportName)
                                     : module.Names.get(function.Name);
    declarations +=
        getCType(module, returnType, state) + " " + exportName.str() + "(";
    for (size_t i = 0; i != params.size(); ++i) {
      if (i)
        declarations += ", ";
      declarations += getCType(module, params[i], state) + " ";
      if (i < function.ParamNames.size())
        declarations += module.Names.get(function.ParamNames[i]).str();
      else
        declarations += "arg" + std::to_string(i);
    }
    if ((functionType.Flags & 1) != 0)
      declarations += (params.empty() ? "..." : ", ...");
    declarations += ");\n";
  }
  for (const semir::Global &global : module.Globals) {
    if (!global.HasCExport)
      continue;
    llvm::StringRef name = global.CExportName.isValid()
                               ? module.Names.get(global.CExportName)
                               : module.Names.get(global.Name);
    declarations += "extern " + getCType(module, global.Type, state) + " " +
                    name.str() + ";\n";
  }

  os << "/* Generated by pllvm. Do not edit. */\n";
  os << "#ifndef " << guard << "\n#define " << guard << "\n\n";
  os << "#include <stdint.h>\n";
  llvm::StringSet<> emittedIncludes;
  emittedIncludes.insert("<stdint.h>");
  for (semir::NameId include : module.CIncludes) {
    llvm::StringRef value = module.Names.get(include);
    if (emittedIncludes.insert(value).second)
      os << "#include " << value << "\n";
  }
  os << "\n";
  for (const std::string &declaration : module.CDeclarations)
    os << declaration << "\n";
  if (!module.CDeclarations.empty())
    os << "\n";
  os << state.Declarations;
  if (!state.Declarations.empty())
    os << "\n";
  os << "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n";
  os << declarations;
  os << "\n#ifdef __cplusplus\n}\n#endif\n\n#endif\n";
  return llvm::Error::success();
}

} // namespace pllvm
