// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/Interface.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/Twine.h"

namespace pllvm::semir {

namespace {

void writeType(const Module &module, TypeId type, llvm::raw_ostream &os) {
  if (!type.isValid()) {
    os << "v";
    return;
  }
  const Type &record = module.Types.get(type);
  switch (record.Kind) {
  case TypeKind::Void:
    os << "v";
    break;
  case TypeKind::Integer:
    os << "i" << record.Data0;
    break;
  case TypeKind::Float:
    os << "f" << record.Data0;
    break;
  case TypeKind::Pointer:
    os << "p" << record.Data1;
    break;
  case TypeKind::Array:
    os << "a" << record.Data1 << "_";
    writeType(module, TypeId(record.Data0), os);
    break;
  case TypeKind::Vector:
    os << "x" << record.Data1 << "_";
    writeType(module, TypeId(record.Data0), os);
    break;
  case TypeKind::Struct: {
    llvm::StringRef name = module.Names.get(NameId(record.Data2));
    if (!name.empty()) {
      os << "s{" << name << "}";
      break;
    }
    os << "{";
    for (TypeId field : module.Types.getTypeList(record.Data0, record.Data1)) {
      writeType(module, field, os);
      os << ",";
    }
    os << "}";
    break;
  }
  case TypeKind::Function:
    os << "fn(";
    for (TypeId parameter :
         module.Types.getTypeList(record.Data1, record.Data2)) {
      writeType(module, parameter, os);
      os << ",";
    }
    os << ")";
    if ((record.Flags & 1) != 0)
      os << "...";
    os << "->";
    writeType(module, TypeId(record.Data0), os);
    break;
  case TypeKind::Label:
    os << "l";
    break;
  case TypeKind::Token:
    os << "t";
    break;
  case TypeKind::Metadata:
    os << "m";
    break;
  case TypeKind::TargetExt:
    os << "e{" << module.Names.get(NameId(record.Data0)) << "}";
    break;
  }
}

} // namespace

void writeInterface(const Module &module, llvm::StringRef modulePath,
                    llvm::StringRef target, llvm::StringRef configuration,
                    llvm::raw_ostream &os) {
  os << "pllvm-interface " << InterfaceVersion << "\n";
  os << "module " << modulePath << "\n";
  os << "target " << target << "\n";
  os << "config " << configuration << "\n";
  for (const Function &function : module.Functions) {
    if (function.IsDeclaration || function.Link == Linkage::Internal ||
        function.Link == Linkage::Private)
      continue;
    os << "function " << module.Names.get(function.Name) << " ";
    writeType(module, function.Type, os);
    os << "\n";
  }
  for (const Global &global : module.Globals) {
    if (global.IsDeclaration || global.Link == Linkage::Internal ||
        global.Link == Linkage::Private)
      continue;
    os << "global " << module.Names.get(global.Name) << " ";
    writeType(module, global.Type, os);
    os << "\n";
  }
}

bool interfaceIsCompatible(llvm::StringRef header, llvm::StringRef target,
                           llvm::StringRef configuration) {
  llvm::SmallVector<llvm::StringRef, 4> lines;
  header.split(lines, "\n");
  if (lines.size() < 4)
    return false;
  if (lines[0] != ("pllvm-interface " + llvm::Twine(InterfaceVersion)).str())
    return false;
  if (!lines[1].starts_with("module "))
    return false;
  if (lines[2] != ("target " + target).str())
    return false;
  return lines[3] == ("config " + configuration).str();
}

} // namespace pllvm::semir
