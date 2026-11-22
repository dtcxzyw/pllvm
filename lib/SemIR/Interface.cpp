// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/Interface.h"

#include "pllvm/Support/Mangling.h"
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
    os << ((record.Flags & 1) != 0 ? "<{" : "{");
    for (TypeId field : module.Types.getTypeList(record.Data0, record.Data1)) {
      writeType(module, field, os);
      os << ",";
    }
    os << ((record.Flags & 1) != 0 ? "}>" : "}");
    break;
  }
  case TypeKind::Function:
    os << "F";
    writeType(module, TypeId(record.Data0), os);
    os << "(";
    for (TypeId parameter :
         module.Types.getTypeList(record.Data1, record.Data2)) {
      writeType(module, parameter, os);
      os << ",";
    }
    os << ")";
    if ((record.Flags & 1) != 0)
      os << "...";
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
  os << "mangling " << ManglingVersion << "\n";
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
  if (lines.size() < 5)
    return false;
  if (lines[0] != ("pllvm-interface " + llvm::Twine(InterfaceVersion)).str())
    return false;
  if (!lines[1].starts_with("module "))
    return false;
  if (lines[2] != ("target " + target).str())
    return false;
  if (lines[3] != ("config " + configuration).str())
    return false;
  return lines[4] == ("mangling " + llvm::Twine(ManglingVersion)).str();
}

namespace {

class TypeReader {
public:
  TypeReader(llvm::StringRef text, Module &module) : Text(text), M(module) {}

  llvm::Expected<TypeId> parse() {
    if (Position >= Text.size())
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "unexpected end of interface type");
    char kind = Text[Position++];
    switch (kind) {
    case 'v':
      return M.VoidType;
    case 'i': {
      uint64_t bits = 0;
      if (llvm::Error error = parseNumber(bits))
        return std::move(error);
      return M.Types.addInteger(static_cast<unsigned>(bits));
    }
    case 'f': {
      uint64_t value = 0;
      if (llvm::Error error = parseNumber(value))
        return std::move(error);
      return M.Types.addFloat(static_cast<FloatKind>(value));
    }
    case 'p': {
      uint64_t addressSpace = 0;
      if (llvm::Error error = parseNumber(addressSpace))
        return std::move(error);
      return M.Types.addPointer(M.VoidType,
                                static_cast<unsigned>(addressSpace));
    }
    case 'a':
    case 'x': {
      uint64_t count = 0;
      if (llvm::Error error = parseNumber(count))
        return std::move(error);
      if (Position >= Text.size() || Text[Position++] != '_')
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed interface aggregate");
      auto element = parse();
      if (!element)
        return element.takeError();
      return kind == 'a' ? M.Types.addArray(*element, count)
                         : M.Types.addVector(*element, count, false);
    }
    case '{': {
      llvm::SmallVector<TypeId, 0> fields;
      if (llvm::Error error = parseFields('}', fields))
        return std::move(error);
      return M.Types.addStruct(fields, false, NameId());
    }
    case '<': {
      if (Position >= Text.size() || Text[Position++] != '{')
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed packed struct");
      llvm::SmallVector<TypeId, 0> fields;
      if (llvm::Error error = parseFields('}', fields))
        return std::move(error);
      if (Position >= Text.size() || Text[Position++] != '>')
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed packed struct");
      return M.Types.addStruct(fields, true, NameId());
    }
    case 'l':
      return M.LabelType;
    case 't':
      return M.TokenType;
    case 'm':
      return M.MetadataType;
    case 'e': {
      if (Position >= Text.size() || Text[Position++] != '{')
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed target extension type");
      llvm::StringRef name = readUntil('}');
      Type type;
      type.Kind = TypeKind::TargetExt;
      type.Data0 = M.Names.add(name).getRawEncoding();
      return M.Types.add(type);
    }
    case 'n': {
      llvm::StringRef name = readUntil('}');
      return M.Types.addNamedStruct(M.Names.add(name));
    }
    case 'F': {
      auto result = parse();
      if (!result)
        return result.takeError();
      if (Position >= Text.size() || Text[Position++] != '(')
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed function type");
      llvm::SmallVector<TypeId, 0> parameters;
      while (Position < Text.size() && Text[Position] != ')') {
        auto parameter = parse();
        if (!parameter)
          return parameter.takeError();
        parameters.push_back(*parameter);
        if (Position < Text.size() && Text[Position] == ',')
          ++Position;
        else
          break;
      }
      if (Position < Text.size() && Text[Position] == ')')
        ++Position;
      bool varArg = false;
      if (Text.substr(Position).starts_with("...")) {
        varArg = true;
        Position += 3;
      }
      return M.Types.addFunction(*result, parameters, varArg);
    }
    default:
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "unknown interface type");
    }
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "unknown interface type");
  }

private:
  llvm::Error parseNumber(uint64_t &value) {
    size_t start = Position;
    while (Position < Text.size() && llvm::isDigit(Text[Position]))
      ++Position;
    if (start == Position)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "expected a number");
    if (Text.slice(start, Position).getAsInteger(10, value))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "invalid number");
    return llvm::Error::success();
  }

  llvm::StringRef readUntil(char terminator) {
    size_t start = Position;
    while (Position < Text.size() && Text[Position] != terminator)
      ++Position;
    llvm::StringRef result = Text.slice(start, Position);
    if (Position < Text.size())
      ++Position;
    return result;
  }

  llvm::Error parseFields(char terminator,
                          llvm::SmallVectorImpl<TypeId> &fields) {
    while (Position < Text.size() && Text[Position] != terminator) {
      auto field = parse();
      if (!field)
        return field.takeError();
      fields.push_back(*field);
      if (Position < Text.size() && Text[Position] == ',')
        ++Position;
      else
        break;
    }
    if (Position >= Text.size() || Text[Position] != terminator)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "unterminated struct type");
    ++Position;
    return llvm::Error::success();
  }

  llvm::StringRef Text;
  Module &M;
  size_t Position = 0;
};

} // namespace

llvm::Expected<std::unique_ptr<Module>> readInterface(llvm::StringRef text) {
  auto module = std::make_unique<Module>();
  module->VoidType = module->Types.addVoid();
  module->LabelType = module->Types.add(Type{TypeKind::Label});
  module->TokenType = module->Types.add(Type{TypeKind::Token});
  module->MetadataType = module->Types.add(Type{TypeKind::Metadata});
  llvm::SmallVector<llvm::StringRef, 0> lines;
  text.split(lines, "\n");
  if (lines.empty() ||
      !lines[0].starts_with(
          ("pllvm-interface " + llvm::Twine(InterfaceVersion)).str()))
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "unsupported interface version");
  for (llvm::StringRef line : lines) {
    if (!line.starts_with("function ") && !line.starts_with("global "))
      continue;
    bool isFunction = line.starts_with("function ");
    line = line.drop_front(isFunction ? 9 : 7);
    size_t space = line.find(' ');
    if (space == llvm::StringRef::npos)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed interface declaration");
    llvm::StringRef name = line.take_front(space);
    llvm::StringRef typeText = line.drop_front(space + 1);
    TypeReader typeReader(typeText, *module);
    auto type = typeReader.parse();
    if (!type)
      return type.takeError();
    if (isFunction) {
      Function function;
      function.Name = module->Names.add(name);
      function.Type = *type;
      function.IsDeclaration = false;
      function.IsExternal = false;
      module->Functions.push_back(function);
    } else {
      Global global;
      global.Name = module->Names.add(name);
      global.Type = *type;
      global.IsDeclaration = false;
      module->Globals.push_back(global);
    }
  }
  return std::unique_ptr<Module>(std::move(module));
}

} // namespace pllvm::semir
