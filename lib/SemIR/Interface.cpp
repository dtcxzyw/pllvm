// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/Interface.h"

#include "pllvm/Support/Mangling.h"
#include "pllvm/Support/Version.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Config/llvm-config.h"

namespace pllvm::semir {

namespace {

std::string hexEncode(llvm::StringRef bytes) {
  static const char Digits[] = "0123456789abcdef";
  std::string result;
  result.reserve(bytes.size() * 2);
  for (unsigned char byte : bytes) {
    result += Digits[byte >> 4];
    result += Digits[byte & 0xf];
  }
  return result;
}

bool hexDecode(llvm::StringRef text, std::string &bytes) {
  if (text.size() % 2 != 0)
    return false;
  bytes.clear();
  bytes.reserve(text.size() / 2);
  for (size_t i = 0; i < text.size(); i += 2) {
    int high = llvm::hexDigitValue(text[i]);
    int low = llvm::hexDigitValue(text[i + 1]);
    if (high < 0 || low < 0)
      return false;
    bytes.push_back(static_cast<char>((high << 4) | low));
  }
  return true;
}

void appendLength(std::string &out, llvm::StringRef text) {
  out += std::to_string(text.size());
  out += ":";
  out += text.str();
}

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
  case TypeKind::Byte:
    os << "b" << record.Data0;
    break;
  case TypeKind::X86AMX:
    os << "A";
    break;
  case TypeKind::Float:
    os << "f" << record.Data0;
    break;
  case TypeKind::Pointer:
    os << "p" << record.Data1 << "_";
    writeType(module, TypeId(record.Data0), os);
    break;
  case TypeKind::Array:
    os << "a" << record.Data1 << "_";
    writeType(module, TypeId(record.Data0), os);
    break;
  case TypeKind::Vector:
    os << ((record.Flags & 1) ? "X" : "x") << record.Data1 << "_";
    writeType(module, TypeId(record.Data0), os);
    break;
  case TypeKind::Struct: {
    NameId name(record.Data2);
    if (name.isValid() && !module.Names.get(name).empty()) {
      NameId moduleId(record.Data3);
      llvm::StringRef definingModule = moduleId.isValid()
                                           ? module.Names.get(moduleId)
                                           : llvm::StringRef(module.ModulePath);
      os << "n{" << definingModule << "," << module.Names.get(name) << "}";
      break;
    }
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
  case TypeKind::TargetExt: {
    os << "e{" << module.Names.get(NameId(record.Data0)) << "}";
    if (record.Data2 == 0 && record.Reserved == 0)
      break;
    os << "(";
    for (TypeId parameter :
         module.Types.getTypeList(record.Data1, record.Data2)) {
      writeType(module, parameter, os);
      os << ",";
    }
    os << ")(";
    for (uint32_t value : module.Types.getTargetExtIntegers(type))
      os << value << ",";
    os << ")";
    break;
  }
  }
}

std::string typeText(const Module &module, TypeId type) {
  std::string text;
  llvm::raw_string_ostream os(text);
  writeType(module, type, os);
  os.flush();
  return text;
}

void writeTypeBody(const Module &module, TypeId type, llvm::raw_ostream &os) {
  const Type &record = module.Types.get(type);
  if (record.Kind != TypeKind::Struct) {
    writeType(module, type, os);
    return;
  }
  if ((record.Flags & 2) != 0) {
    os << "opaque";
    return;
  }
  os << ((record.Flags & 1) != 0 ? "<{" : "{");
  for (TypeId field : module.Types.getTypeList(record.Data0, record.Data1)) {
    writeType(module, field, os);
    os << ",";
  }
  os << ((record.Flags & 1) != 0 ? "}>" : "}");
}

std::string encodeConstant(const Module &module, ConstantId id) {
  const Constant &constant = module.Constants.get(id);
  switch (constant.Kind) {
  case ConstantKind::Integer: {
    const llvm::APInt &value = module.Constants.getInteger(id);
    llvm::SmallString<64> bits;
    value.toString(bits, 16, false);
    return "i" + std::to_string(value.getBitWidth()) + ":" + bits.str().str();
  }
  case ConstantKind::Float: {
    llvm::APInt bits = module.Constants.getFloat(id).bitcastToAPInt();
    llvm::SmallString<64> text;
    bits.toString(text, 16, false);
    return "d" + std::to_string(bits.getBitWidth()) + ":" + text.str().str();
  }
  case ConstantKind::Null:
    return "0";
  case ConstantKind::Zero:
    return "z";
  case ConstantKind::Undef:
    return "u";
  case ConstantKind::Poison:
    return "p";
  case ConstantKind::String:
    return "s" + hexEncode(module.Constants.getString(id));
  case ConstantKind::Splat: {
    llvm::ArrayRef<ConstantId> elements = module.Constants.getElements(id);
    std::string result = "S" + std::to_string(elements.size()) + ":";
    for (ConstantId element : elements)
      appendLength(result, encodeConstant(module, element));
    return result;
  }
  case ConstantKind::List:
  case ConstantKind::Array:
  case ConstantKind::Struct:
  case ConstantKind::Vector: {
    char prefix =
        constant.Kind == ConstantKind::List
            ? 'l'
            : (constant.Kind == ConstantKind::Array
                   ? 'a'
                   : (constant.Kind == ConstantKind::Struct ? 't' : 'v'));
    llvm::ArrayRef<ConstantId> elements = module.Constants.getElements(id);
    std::string result =
        std::string(1, prefix) + std::to_string(elements.size()) + ":";
    for (ConstantId element : elements)
      appendLength(result, encodeConstant(module, element));
    return result;
  }
  case ConstantKind::Global: {
    const Global &global = module.Globals[constant.Data0];
    std::string name = module.Names.get(global.Name).str();
    return "g" + std::to_string(name.size()) + ":" + name;
  }
  case ConstantKind::Function: {
    const Function &function = module.Functions[constant.Data0];
    std::string name = module.Names.get(function.Name).str();
    return "n" + std::to_string(name.size()) + ":" + name;
  }
  case ConstantKind::BlockAddress: {
    llvm::StringRef function = module.Names.get(NameId(constant.Data0));
    llvm::StringRef block = module.Names.get(NameId(constant.Data1));
    std::string result =
        "b" + std::to_string(function.size()) + ":" + function.str();
    result += std::to_string(block.size()) + ":" + block.str();
    return result;
  }
  case ConstantKind::Alias:
  case ConstantKind::TokenNone:
    return "T";
  case ConstantKind::InlineAsm:
    return "z";
  case ConstantKind::Expr: {
    llvm::ArrayRef<ConstantId> operands = module.Constants.getElements(id);
    std::string result = "x" + std::to_string(constant.Data0) + ":" +
                         std::to_string(constant.Data3) + ":" +
                         std::to_string(constant.Data4) + ":" +
                         std::to_string(operands.size()) + ":" +
                         std::to_string(constant.HasRange ? 1 : 0) + ":" +
                         std::to_string(constant.RangeStart) + ":" +
                         std::to_string(constant.RangeEnd) + ":";
    for (ConstantId operand : operands) {
      appendLength(result,
                   typeText(module, module.Constants.get(operand).Type));
      appendLength(result, encodeConstant(module, operand));
    }
    return result;
  }
  }
  return "z";
}

void writeAttribute(const Module &module, const Attribute &attribute,
                    llvm::StringRef ownerKind, llvm::StringRef ownerName,
                    llvm::StringRef slot, llvm::raw_ostream &os) {
  char kind = 'e';
  std::string name = module.Names.get(attribute.Name).str();
  std::string value;
  switch (attribute.Kind) {
  case AttributeKind::Enum:
    kind = 'e';
    break;
  case AttributeKind::String:
    kind = 's';
    value = hexEncode(name);
    name = "-";
    break;
  case AttributeKind::Integer:
    kind = 'i';
    value = std::to_string(attribute.Value);
    break;
  case AttributeKind::Type:
    kind = 't';
    value = typeText(module, attribute.Type);
    break;
  case AttributeKind::Memory:
    kind = 'm';
    value = std::to_string(attribute.Data0);
    break;
  case AttributeKind::Captures:
    kind = 'c';
    value = std::to_string(attribute.Data0);
    break;
  case AttributeKind::AllocSize:
    kind = 'a';
    value = std::to_string(attribute.Value);
    if (!attribute.Values.empty())
      value += ";" + std::to_string(attribute.Values[0]);
    break;
  case AttributeKind::Range:
    kind = 'r';
    value = typeText(module, attribute.Type) + ";" +
            module.Names.get(attribute.Text).str();
    break;
  case AttributeKind::VScaleRange:
    kind = 'v';
    value = std::to_string(attribute.Value);
    if (!attribute.Values.empty())
      value += ";" + std::to_string(attribute.Values[0]);
    break;
  case AttributeKind::AllocKind:
    kind = 'k';
    value = hexEncode(module.Names.get(attribute.Text));
    break;
  case AttributeKind::NoFPClass:
    kind = 'n';
    value = std::to_string(attribute.Data0);
    break;
  case AttributeKind::Alignment:
    kind = 'A';
    value = std::to_string(attribute.Value);
    break;
  case AttributeKind::StackAlignment:
    kind = 'S';
    value = std::to_string(attribute.Value);
    break;
  case AttributeKind::Dereferenceable:
    kind = 'D';
    value = std::to_string(attribute.Value);
    break;
  case AttributeKind::DereferenceableOrNull:
    kind = 'O';
    value = std::to_string(attribute.Value);
    break;
  case AttributeKind::ByVal:
    kind = 'B';
    value = typeText(module, attribute.Type);
    break;
  case AttributeKind::ByRef:
    kind = 'b';
    value = typeText(module, attribute.Type);
    break;
  case AttributeKind::StructRet:
    kind = 'R';
    value = typeText(module, attribute.Type);
    break;
  case AttributeKind::Preallocated:
    kind = 'P';
    value = typeText(module, attribute.Type);
    break;
  case AttributeKind::InAlloca:
    kind = 'I';
    value = typeText(module, attribute.Type);
    break;
  case AttributeKind::ElementType:
    kind = 'E';
    value = typeText(module, attribute.Type);
    break;
  case AttributeKind::Initializes:
    kind = 'N';
    value = hexEncode(module.Names.get(attribute.Text));
    break;
  case AttributeKind::UWTable:
    kind = 'U';
    value = std::to_string(attribute.Value);
    break;
  case AttributeKind::DenormalFPEnv:
    kind = 'F';
    value = hexEncode(module.Names.get(attribute.Text));
    break;
  case AttributeKind::DeadOnReturn:
    kind = 'J';
    value = std::string(attribute.Values.empty() ? "0;" : "1;") +
            std::to_string(attribute.Value);
    break;
  }
  os << "attr " << ownerKind << " " << ownerName << " " << slot << " " << kind
     << " " << name << " " << value.size() << " " << value << "\n";
}

void writeAttributes(const Module &module, llvm::StringRef ownerKind,
                     llvm::StringRef ownerName,
                     llvm::ArrayRef<AttributeId> attributes,
                     llvm::StringRef slot, llvm::raw_ostream &os) {
  for (AttributeId id : attributes)
    writeAttribute(module, module.Attributes.get(id), ownerKind, ownerName,
                   slot, os);
}

} // namespace

void writeInterface(const Module &module, llvm::StringRef modulePath,
                    llvm::StringRef target, llvm::StringRef dataLayout,
                    llvm::StringRef configuration, llvm::raw_ostream &os) {
  os << "pllvm-interface " << InterfaceVersion << "\n";
  llvm::StringRef packageName = module.ModulePath.empty()
                                    ? llvm::StringRef(modulePath)
                                    : llvm::StringRef(module.ModulePath);
  if (size_t dot = packageName.find('.'); dot != llvm::StringRef::npos)
    packageName = packageName.take_front(dot);
  os << "package " << packageName << "\n";
  os << "module " << modulePath << "\n";
  os << "pllvm-version " << pllvm::version() << "\n";
  os << "llvm-version " << LLVM_VERSION_MAJOR << "\n";
  os << "llvm-version-full " << LLVM_VERSION_STRING << "\n";
  os << "target " << target << "\n";
  os << "datalayout " << dataLayout << "\n";
  os << "config " << configuration << "\n";
  os << "mangling " << ManglingVersion << "\n";
  for (const std::string &path : module.ImportPaths)
    os << "imports " << path << "\n";
  os << "cache-hash " << llvm::utohexstr(module.CacheHash) << "\n";
  for (const ExportedType &type : module.ExportedTypes) {
    os << "type " << module.Names.get(type.Name) << " ";
    writeTypeBody(module, type.Type, os);
    os << "\n";
  }
  for (const MetaItem &item : module.MetaItems) {
    llvm::StringRef kind = "function";
    if (item.Kind == MetaItemKind::Template)
      kind = "template";
    else if (item.Kind == MetaItemKind::ProcMacro)
      kind = "proc_macro";
    else if (item.Kind == MetaItemKind::Macro)
      kind = "macro";
    os << "meta " << kind << " " << module.Names.get(item.Name) << " "
       << hexEncode(item.Text) << " " << (item.HasFastMathDefaults ? 1 : 0)
       << " " << item.FastMathFlags << "\n";
  }
  for (const ExportedConstant &constant : module.ExportedConstants) {
    os << "constant " << module.Names.get(constant.Name) << " "
       << typeText(module, constant.Type) << " "
       << encodeConstant(module, constant.Value) << "\n";
  }
  for (const Function &function : module.Functions) {
    if (function.IsPlaceholder || function.IsImported ||
        function.Link == Linkage::Internal || function.Link == Linkage::Private)
      continue;
    os << (function.IsDeclaration ? "declare function " : "function ")
       << module.Names.get(function.Name) << " ";
    writeType(module, function.Type, os);
    os << "\n";
  }
  for (const Global &global : module.Globals) {
    if (global.IsImported || global.Link == Linkage::Internal ||
        global.Link == Linkage::Private)
      continue;
    os << (global.IsDeclaration ? "declare global " : "global ")
       << module.Names.get(global.Name) << " ";
    writeType(module, global.Type, os);
    os << "\n";
  }
  for (const Function &function : module.Functions) {
    if (function.IsPlaceholder || function.Link == Linkage::Internal ||
        function.Link == Linkage::Private)
      continue;
    if (function.IsDeclaration && function.Link == Linkage::External &&
        function.Vis == Visibility::Default &&
        function.DLLStorage == DLLStorageClass::Default &&
        function.CC == CallingConv::C && !function.DsoLocal &&
        function.UnnamedAddr == 0 && function.AddressSpace == 0 &&
        !function.Partition.isValid())
      continue;
    os << "function-props " << module.Names.get(function.Name) << " "
       << static_cast<unsigned>(function.Link) << " "
       << static_cast<unsigned>(function.Vis) << " "
       << static_cast<unsigned>(function.DLLStorage) << " "
       << static_cast<unsigned>(function.CC) << " "
       << (function.DsoLocal ? 1 : 0) << " "
       << static_cast<unsigned>(function.UnnamedAddr) << " "
       << function.AddressSpace << " "
       << (function.Partition.isValid()
               ? hexEncode(module.Names.get(function.Partition))
               : std::string("-"))
       << " "
       << (function.Section.isValid()
               ? hexEncode(module.Names.get(function.Section))
               : std::string("-"))
       << " "
       << (function.Comdat.isValid()
               ? hexEncode(module.Names.get(function.Comdat))
               : std::string("-"))
       << " "
       << (function.GC.isValid() ? hexEncode(module.Names.get(function.GC))
                                 : std::string("-"))
       << " "
       << (function.Personality.isValid()
               ? hexEncode(module.Names.get(function.Personality))
               : std::string("-"))
       << "\n";
  }
  for (const Global &global : module.Globals) {
    if (global.Link == Linkage::Internal || global.Link == Linkage::Private)
      continue;
    if (global.IsDeclaration && global.Link == Linkage::External &&
        global.Vis == Visibility::Default &&
        global.DLLStorage == DLLStorageClass::Default && !global.IsConstant &&
        !global.IsThreadLocal && !global.DsoLocal && global.UnnamedAddr == 0 &&
        !global.ExternallyInitialized && global.Alignment == 0 &&
        global.AddressSpace == 0 && !global.Section.isValid() &&
        !global.Comdat.isValid() && !global.Partition.isValid())
      continue;
    os << "global-props " << module.Names.get(global.Name) << " "
       << static_cast<unsigned>(global.Link) << " "
       << static_cast<unsigned>(global.Vis) << " "
       << static_cast<unsigned>(global.DLLStorage) << " "
       << (global.IsConstant ? 1 : 0) << " " << (global.IsThreadLocal ? 1 : 0)
       << " " << static_cast<unsigned>(global.TLS) << " "
       << (global.DsoLocal ? 1 : 0) << " "
       << static_cast<unsigned>(global.UnnamedAddr) << " "
       << (global.ExternallyInitialized ? 1 : 0) << " " << global.Alignment
       << " " << global.AddressSpace << " "
       << (global.Section.isValid()
               ? hexEncode(module.Names.get(global.Section))
               : std::string("-"))
       << " "
       << (global.Comdat.isValid() ? hexEncode(module.Names.get(global.Comdat))
                                   : std::string("-"))
       << " "
       << (global.Partition.isValid()
               ? hexEncode(module.Names.get(global.Partition))
               : std::string("-"))
       << "\n";
  }
  for (const Alias &alias : module.Aliases) {
    if (alias.IsImported || alias.Link == Linkage::Internal ||
        alias.Link == Linkage::Private)
      continue;
    llvm::StringRef aliasee;
    if (alias.Aliasee.isValid()) {
      const Value &value = module.Values.get(alias.Aliasee);
      if (value.Kind == ValueKind::Constant) {
        const Constant &constant = module.Constants.get(ConstantId(value.Data));
        if (constant.Kind == ConstantKind::Function)
          aliasee = module.Names.get(module.Functions[constant.Data0].Name);
        else if (constant.Kind == ConstantKind::Global)
          aliasee = module.Names.get(module.Globals[constant.Data0].Name);
      }
    }
    os << "alias " << module.Names.get(alias.Name) << " "
       << typeText(module, alias.Type) << " " << aliasee << " "
       << static_cast<unsigned>(alias.Link) << " "
       << static_cast<unsigned>(alias.Vis) << " " << (alias.IsIFunc ? 1 : 0)
       << " " << (alias.DsoLocal ? 1 : 0) << " "
       << static_cast<unsigned>(alias.UnnamedAddr) << " "
       << static_cast<unsigned>(alias.DLLStorage) << " "
       << (alias.IsThreadLocal ? 1 : 0) << " "
       << static_cast<unsigned>(alias.TLS) << " "
       << (alias.Partition.isValid()
               ? hexEncode(module.Names.get(alias.Partition))
               : std::string("-"))
       << "\n";
  }
  for (const Comdat &comdat : module.Comdats)
    os << "comdat " << module.Names.get(comdat.Name) << " "
       << module.Names.get(comdat.Kind) << "\n";

  for (const Function &function : module.Functions) {
    if (function.IsPlaceholder || function.Link == Linkage::Internal ||
        function.Link == Linkage::Private)
      continue;
    llvm::StringRef name = module.Names.get(function.Name);
    writeAttributes(module, "function", name, function.ReturnAttributes,
                    "return", os);
    writeAttributes(module, "function", name, function.Attributes, "function",
                    os);
    for (size_t i = 0; i != function.ParamAttributes.size(); ++i)
      writeAttributes(module, "function", name, function.ParamAttributes[i],
                      ("param" + llvm::Twine(i)).str(), os);
    auto writeTarget = [&](NameId value, llvm::StringRef attributeName) {
      if (!value.isValid() || module.Names.get(value).empty())
        return;
      std::string encoded =
          hexEncode((attributeName + "=" + module.Names.get(value)).str());
      os << "attr function " << name << " function s - " << encoded.size()
         << " " << encoded << "\n";
    };
    writeTarget(function.TargetCpu, "target-cpu");
    writeTarget(function.TargetFeatures, "target-features");
    writeTarget(function.TuneCpu, "tune-cpu");
  }
  for (const Global &global : module.Globals) {
    if (global.Link == Linkage::Internal || global.Link == Linkage::Private)
      continue;
    writeAttributes(module, "global", module.Names.get(global.Name),
                    global.Attributes, "global", os);
  }
}

bool interfaceIsCompatible(llvm::StringRef header, llvm::StringRef modulePath,
                           llvm::StringRef target, llvm::StringRef dataLayout,
                           llvm::StringRef configuration) {
  llvm::SmallVector<llvm::StringRef, 16> lines;
  header.split(lines, "\n");
  if (lines.empty() ||
      lines[0] != ("pllvm-interface " + llvm::Twine(InterfaceVersion)).str())
    return false;
  bool sawModule = false;
  bool sawTarget = false;
  bool sawDataLayout = false;
  bool sawConfiguration = false;
  bool sawMangling = false;
  for (llvm::StringRef line : lines) {
    if (line.starts_with("module ")) {
      if (!modulePath.empty() && line.drop_front(7) != modulePath)
        return false;
      sawModule = true;
    } else if (line == ("target " + target).str()) {
      sawTarget = true;
    } else if (line == ("datalayout " + dataLayout).str()) {
      sawDataLayout = true;
    } else if (line == ("config " + configuration).str()) {
      sawConfiguration = true;
    } else if (line == ("mangling " + llvm::Twine(ManglingVersion)).str()) {
      sawMangling = true;
    } else if (line.starts_with("llvm-version ")) {
      unsigned major = 0;
      if (line.drop_front(13).getAsInteger(10, major) ||
          major != LLVM_VERSION_MAJOR)
        return false;
    }
  }
  return sawModule && sawTarget && sawDataLayout && sawConfiguration &&
         sawMangling;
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
    case 'b': {
      uint64_t bits = 0;
      if (llvm::Error error = parseNumber(bits))
        return std::move(error);
      return M.Types.addByte(static_cast<unsigned>(bits));
    }
    case 'A':
      return M.Types.addX86AMX();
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
      if (Position >= Text.size() || Text[Position++] != '_')
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed pointer type");
      auto pointee = parse();
      if (!pointee)
        return pointee.takeError();
      return M.Types.addPointer(*pointee, static_cast<unsigned>(addressSpace));
    }
    case 'a':
    case 'x':
    case 'X': {
      uint64_t count = 0;
      if (llvm::Error error = parseNumber(count))
        return std::move(error);
      if (Position >= Text.size() || Text[Position++] != '_')
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed interface aggregate");
      auto element = parse();
      if (!element)
        return element.takeError();
      if (kind == 'a')
        return M.Types.addArray(*element, count);
      return M.Types.addVector(*element, count, kind == 'X');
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
      llvm::SmallVector<TypeId, 0> parameters;
      llvm::SmallVector<uint32_t, 0> integers;
      if (Position < Text.size() && Text[Position] == '(') {
        ++Position;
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
      }
      if (Position < Text.size() && Text[Position] == '(') {
        ++Position;
        while (Position < Text.size() && Text[Position] != ')') {
          uint64_t value = 0;
          if (llvm::Error error = parseNumber(value))
            return std::move(error);
          integers.push_back(static_cast<uint32_t>(value));
          if (Position < Text.size() && Text[Position] == ',')
            ++Position;
          else
            break;
        }
        if (Position < Text.size() && Text[Position] == ')')
          ++Position;
      }
      return M.Types.addTargetExt(M.Names.add(name), parameters, integers);
    }
    case 'n': {
      llvm::StringRef contents = readUntil('}');
      size_t comma = contents.find(',');
      llvm::StringRef definingModule = comma == llvm::StringRef::npos
                                           ? llvm::StringRef()
                                           : contents.take_front(comma);
      llvm::StringRef name = comma == llvm::StringRef::npos
                                 ? contents
                                 : contents.drop_front(comma + 1);
      return getNamedType(name, definingModule);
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
  }

  TypeId getNamedType(llvm::StringRef name,
                      llvm::StringRef definingModule = {}) {
    NameId nameId = M.Names.add(name);
    NameId moduleId =
        definingModule.empty() ? NameId() : M.Names.add(definingModule);
    for (size_t i = 0; i != M.Types.size(); ++i) {
      TypeId id(static_cast<uint32_t>(i));
      const Type &type = M.Types.get(id);
      if (type.Kind != TypeKind::Struct || NameId(type.Data2) != nameId)
        continue;
      NameId existingModule = M.Types.getStructModule(id);
      if ((!moduleId.isValid() && !existingModule.isValid()) ||
          existingModule == moduleId)
        return id;
    }
    TypeId result = M.Types.addNamedStruct(nameId);
    if (moduleId.isValid())
      M.Types.setStructModule(result, moduleId);
    return result;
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

class ConstantReader {
public:
  ConstantReader(llvm::StringRef text, Module &module,
                 llvm::StringMap<FunctionId> &functions,
                 llvm::StringMap<GlobalId> &globals)
      : Text(text), M(module), Functions(functions), Globals(globals) {}

  llvm::Expected<ConstantId> parse(TypeId expected) {
    if (Text.empty())
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "empty interface constant");
    char kind = Text[0];
    llvm::StringRef body = Text.drop_front();
    switch (kind) {
    case 'i': {
      llvm::StringRef widthText;
      llvm::StringRef valueText;
      if (!split(body, widthText, valueText))
        return error("malformed integer constant");
      uint64_t width = 0;
      if (widthText.getAsInteger(10, width))
        return error("malformed integer width");
      llvm::APInt value(static_cast<unsigned>(width), valueText, 16);
      return M.Constants.addInteger(expected, value);
    }
    case 'd': {
      llvm::StringRef widthText;
      llvm::StringRef valueText;
      if (!split(body, widthText, valueText))
        return error("malformed floating constant");
      uint64_t width = 0;
      if (widthText.getAsInteger(10, width))
        return error("malformed floating width");
      const Type &type = M.Types.get(expected);
      const llvm::fltSemantics *semantics = &llvm::APFloat::IEEEsingle();
      switch (static_cast<FloatKind>(type.Data0)) {
      case FloatKind::Half:
        semantics = &llvm::APFloat::IEEEhalf();
        break;
      case FloatKind::BFloat:
        semantics = &llvm::APFloat::BFloat();
        break;
      case FloatKind::Float:
        semantics = &llvm::APFloat::IEEEsingle();
        break;
      case FloatKind::Double:
        semantics = &llvm::APFloat::IEEEdouble();
        break;
      case FloatKind::X86_FP80:
        semantics = &llvm::APFloat::x87DoubleExtended();
        break;
      case FloatKind::FP128:
        semantics = &llvm::APFloat::IEEEquad();
        break;
      case FloatKind::PPC_FP128:
        semantics = &llvm::APFloat::PPCDoubleDouble();
        break;
      }
      return M.Constants.addFloat(
          expected,
          llvm::APFloat(*semantics, llvm::APInt(static_cast<unsigned>(width),
                                                valueText, 16)));
    }
    case 'T':
      return M.Constants.addSimple(ConstantKind::TokenNone, expected);
    case '0':
      return M.Constants.addSimple(ConstantKind::Null, expected);
    case 'z':
      return M.Constants.addSimple(ConstantKind::Zero, expected);
    case 'u':
      return M.Constants.addSimple(ConstantKind::Undef, expected);
    case 'p':
      return M.Constants.addSimple(ConstantKind::Poison, expected);
    case 'b': {
      llvm::StringRef function;
      llvm::StringRef block;
      llvm::StringRef rest;
      if (!takeLength(body, function) || !takeLength(body, block))
        return error("malformed block address constant");
      (void)rest;
      Constant constant;
      constant.Kind = ConstantKind::BlockAddress;
      constant.Type = expected;
      constant.Data0 = M.Names.add(function).getRawEncoding();
      constant.Data1 = M.Names.add(block).getRawEncoding();
      ConstantId id = M.Constants.addExpr(expected, 0, {});
      Constant &stored = M.Constants.get(id);
      stored.Kind = ConstantKind::BlockAddress;
      stored.Data0 = constant.Data0;
      stored.Data1 = constant.Data1;
      return id;
    }
    case 's': {
      std::string bytes;
      if (!hexDecode(body, bytes))
        return error("malformed string constant");
      return M.Constants.addString(expected, bytes);
    }
    case 'S': {
      llvm::StringRef countText;
      llvm::StringRef values;
      if (!split(body, countText, values))
        return error("malformed splat constant");
      uint64_t count = 0;
      if (countText.getAsInteger(10, count))
        return error("malformed splat count");
      const Type &type = M.Types.get(expected);
      llvm::SmallVector<ConstantId, 0> elements;
      for (uint64_t i = 0; i != count; ++i) {
        llvm::StringRef elementText;
        if (!takeLength(values, elementText))
          return error("truncated splat constant");
        ConstantReader reader(elementText, M, Functions, Globals);
        auto element = reader.parse(TypeId(type.Data0));
        if (!element)
          return element.takeError();
        elements.push_back(*element);
      }
      return M.Constants.addAggregate(ConstantKind::Splat, expected, elements);
    }
    case 'l':
    case 'a':
    case 't':
    case 'v': {
      llvm::StringRef countText;
      llvm::StringRef values;
      if (!split(body, countText, values))
        return error("malformed aggregate constant");
      uint64_t count = 0;
      if (countText.getAsInteger(10, count))
        return error("malformed aggregate count");
      const Type &type = M.Types.get(expected);
      llvm::SmallVector<TypeId, 0> elementTypes;
      ConstantKind aggregateKind =
          kind == 'l' ? ConstantKind::List
                      : (kind == 'a' ? ConstantKind::Array
                                     : (kind == 't' ? ConstantKind::Struct
                                                    : ConstantKind::Vector));
      if (kind == 'l') {
        llvm::ArrayRef<TypeId> parameters =
            M.Types.getTypeList(type.Data1, type.Data2);
        TypeId element = parameters.empty() ? M.VoidType : parameters.front();
        for (uint64_t i = 0; i != count; ++i)
          elementTypes.push_back(element);
      } else if (kind == 'a' || kind == 'v') {
        for (uint64_t i = 0; i != count; ++i)
          elementTypes.push_back(TypeId(type.Data0));
      } else {
        for (TypeId field : M.Types.getTypeList(type.Data0, type.Data1))
          elementTypes.push_back(field);
      }
      llvm::SmallVector<ConstantId, 0> elements;
      for (uint64_t i = 0; i != count; ++i) {
        llvm::StringRef elementText;
        if (!takeLength(values, elementText))
          return error("truncated aggregate constant");
        ConstantReader reader(elementText, M, Functions, Globals);
        TypeId elementType;
        if (elementTypes.empty())
          elementType = expected;
        else if (i < elementTypes.size())
          elementType = elementTypes[i];
        else
          return error("too many aggregate elements");
        auto element = reader.parse(elementType);
        if (!element)
          return element.takeError();
        elements.push_back(*element);
      }
      return M.Constants.addAggregate(aggregateKind, expected, elements);
    }
    case 'g':
    case 'n': {
      llvm::StringRef name;
      if (!takeLength(body, name))
        return error("malformed symbol constant");
      if (kind == 'g') {
        auto it = Globals.find(name);
        if (it == Globals.end())
          return error("unknown global constant");
        return M.Constants.addGlobal(expected, it->second);
      }
      auto it = Functions.find(name);
      if (it == Functions.end())
        return error("unknown function constant");
      return M.Constants.addFunction(expected, it->second);
    }
    case 'x': {
      llvm::StringRef opcodeText;
      llvm::StringRef sourceText;
      llvm::StringRef predicateText;
      llvm::StringRef countText;
      llvm::StringRef hasRangeText;
      llvm::StringRef rangeStartText;
      llvm::StringRef rangeEndText;
      llvm::StringRef values;
      if (!split(body, opcodeText, values) ||
          !split(values, sourceText, values) ||
          !split(values, predicateText, values) ||
          !split(values, countText, values) ||
          !split(values, hasRangeText, values) ||
          !split(values, rangeStartText, values) ||
          !split(values, rangeEndText, values))
        return error("malformed expression constant");
      uint64_t opcode = 0;
      uint64_t sourceType = 0;
      uint64_t predicate = 0;
      uint64_t count = 0;
      uint64_t hasRange = 0;
      uint64_t rangeStart = 0;
      uint64_t rangeEnd = 0;
      if (opcodeText.getAsInteger(10, opcode) ||
          sourceText.getAsInteger(10, sourceType) ||
          predicateText.getAsInteger(10, predicate) ||
          countText.getAsInteger(10, count) ||
          hasRangeText.getAsInteger(10, hasRange) ||
          rangeStartText.getAsInteger(10, rangeStart) ||
          rangeEndText.getAsInteger(10, rangeEnd))
        return error("malformed expression constant");
      llvm::SmallVector<ConstantId, 0> operands;
      for (uint64_t i = 0; i != count; ++i) {
        llvm::StringRef typeEncoded;
        llvm::StringRef constantText;
        if (!takeLength(values, typeEncoded) ||
            !takeLength(values, constantText))
          return error("truncated expression constant");
        TypeReader typeReader(typeEncoded, M);
        auto type = typeReader.parse();
        if (!type)
          return type.takeError();
        ConstantReader reader(constantText, M, Functions, Globals);
        auto operand = reader.parse(*type);
        if (!operand)
          return operand.takeError();
        operands.push_back(*operand);
      }
      ConstantId result = M.Constants.addExpr(
          expected, static_cast<unsigned>(opcode), operands);
      Constant &stored = M.Constants.get(result);
      stored.Data3 = static_cast<uint32_t>(sourceType);
      stored.Data4 = static_cast<uint32_t>(predicate);
      stored.HasRange = hasRange != 0;
      stored.RangeStart = rangeStart;
      stored.RangeEnd = rangeEnd;
      return result;
    }
    default:
      return error("unknown interface constant");
    }
  }

private:
  llvm::Expected<ConstantId> error(llvm::StringRef message) {
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   message.str());
  }
  static bool split(llvm::StringRef text, llvm::StringRef &first,
                    llvm::StringRef &rest) {
    size_t colon = text.find(':');
    if (colon == llvm::StringRef::npos)
      return false;
    first = text.take_front(colon);
    rest = text.drop_front(colon + 1);
    return true;
  }
  static bool takeLength(llvm::StringRef &text, llvm::StringRef &value) {
    size_t colon = text.find(':');
    if (colon == llvm::StringRef::npos)
      return false;
    uint64_t length = 0;
    if (text.take_front(colon).getAsInteger(10, length))
      return false;
    text = text.drop_front(colon + 1);
    if (length > text.size())
      return false;
    value = text.take_front(length);
    text = text.drop_front(length);
    return true;
  }

  llvm::StringRef Text;
  Module &M;
  llvm::StringMap<FunctionId> &Functions;
  llvm::StringMap<GlobalId> &Globals;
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
    if (line.starts_with("module "))
      module->ModulePath = line.drop_front(7).str();
    else if (line.starts_with("package "))
      module->PackageName = line.drop_front(8).str();
    else if (line.starts_with("pllvm-version "))
      module->PllvmVersion = line.drop_front(14).str();
    else if (line.starts_with("llvm-version "))
      module->LLVMVersion = line.drop_front(13).str();
    else if (line.starts_with("target "))
      module->TargetTriple = line.drop_front(7).str();
    else if (line.starts_with("datalayout "))
      module->DataLayout = line.drop_front(11).str();
    else if (line.starts_with("config "))
      module->Configuration = line.drop_front(7).str();
  }

  // Types first so recursive references and signatures resolve.
  for (llvm::StringRef line : lines) {
    if (!line.starts_with("type "))
      continue;
    line = line.drop_front(5);
    size_t space = line.find(' ');
    if (space == llvm::StringRef::npos)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed interface type");
    llvm::StringRef name = line.take_front(space);
    llvm::StringRef body = line.drop_front(space + 1);
    TypeReader namedReader(body, *module);
    TypeId named = namedReader.getNamedType(name, module->ModulePath);
    module->ExportedTypes.push_back({module->Names.add(name), named});
    if (body == "opaque") {
      module->Types.setStructOpaque(named, true);
      continue;
    }
    TypeReader bodyReader(body, *module);
    auto bodyType = bodyReader.parse();
    if (!bodyType)
      return bodyType.takeError();
    const Type &record = module->Types.get(*bodyType);
    if (record.Kind != TypeKind::Struct)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "interface type body is not a struct");
    llvm::SmallVector<TypeId, 0> fields;
    for (TypeId field : module->Types.getTypeList(record.Data0, record.Data1))
      fields.push_back(field);
    module->Types.setStructBody(named, fields, (record.Flags & 1) != 0);
  }

  for (llvm::StringRef line : lines) {
    if (!line.starts_with("meta "))
      continue;
    line = line.drop_front(5);
    size_t space = line.find(' ');
    if (space == llvm::StringRef::npos)
      continue;
    llvm::StringRef kind = line.take_front(space);
    llvm::StringRef rest = line.drop_front(space + 1);
    size_t nameEnd = rest.find(' ');
    llvm::StringRef name =
        nameEnd == llvm::StringRef::npos ? rest : rest.take_front(nameEnd);
    llvm::StringRef encodedText = nameEnd == llvm::StringRef::npos
                                      ? llvm::StringRef()
                                      : rest.drop_front(nameEnd + 1);
    MetaItemKind metaKind = MetaItemKind::MetaFunction;
    if (kind == "template")
      metaKind = MetaItemKind::Template;
    else if (kind == "proc_macro")
      metaKind = MetaItemKind::ProcMacro;
    else if (kind == "macro")
      metaKind = MetaItemKind::Macro;
    MetaItem item;
    item.Name = module->Names.add(name);
    item.Kind = metaKind;
    llvm::StringRef encoded = encodedText;
    size_t encodedEnd = encoded.find(' ');
    llvm::StringRef options = encodedEnd == llvm::StringRef::npos
                                  ? llvm::StringRef()
                                  : encoded.drop_front(encodedEnd + 1);
    if (encodedEnd != llvm::StringRef::npos)
      encoded = encoded.take_front(encodedEnd);
    if (!encoded.empty() && !hexDecode(encoded, item.Text))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed meta text");
    llvm::SmallVector<llvm::StringRef, 4> fields;
    options.split(fields, ' ', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    if (fields.size() > 0) {
      uint64_t hasDefaults = 0;
      if (!fields[0].getAsInteger(10, hasDefaults))
        item.HasFastMathDefaults = hasDefaults != 0;
    }
    if (fields.size() > 1) {
      uint64_t flags = 0;
      if (!fields[1].getAsInteger(10, flags))
        item.FastMathFlags = static_cast<uint16_t>(flags);
    }
    if (fields.size() > 2 && !hexDecode(fields[2], item.Origin))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed meta origin");
    if (fields.size() > 3) {
      uint64_t line = 0;
      if (!fields[3].getAsInteger(10, line))
        item.OriginLine = static_cast<uint32_t>(line);
    }
    module->MetaItems.push_back(std::move(item));
  }

  for (llvm::StringRef line : lines) {
    if (line.starts_with("imports ")) {
      line = line.drop_front(8);
      if (!line.empty())
        module->ImportPaths.push_back(line.str());
      continue;
    }
    if (line.starts_with("cache-hash ")) {
      uint64_t hash = 0;
      if (!line.drop_front(11).getAsInteger(16, hash))
        module->CacheHash = hash;
    }
  }

  llvm::StringMap<FunctionId> functions;
  llvm::StringMap<GlobalId> globals;
  for (llvm::StringRef line : lines) {
    bool declaration = false;
    bool isFunction = false;
    if (line.starts_with("declare function ")) {
      declaration = true;
      isFunction = true;
      line = line.drop_front(17);
    } else if (line.starts_with("declare global ")) {
      declaration = true;
      line = line.drop_front(15);
    } else if (line.starts_with("function ")) {
      isFunction = true;
      line = line.drop_front(9);
    } else if (line.starts_with("global ")) {
      line = line.drop_front(7);
    } else {
      continue;
    }
    size_t space = line.find(' ');
    if (space == llvm::StringRef::npos)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed interface declaration");
    llvm::StringRef name = line.take_front(space);
    llvm::StringRef typeEncoded = line.drop_front(space + 1);
    TypeReader typeReader(typeEncoded, *module);
    auto type = typeReader.parse();
    if (!type)
      return type.takeError();
    if (isFunction) {
      Function function;
      function.Name = module->Names.add(name);
      function.Type = *type;
      function.IsDeclaration = declaration;
      function.IsExternal = declaration;
      functions[name] =
          FunctionId(static_cast<uint32_t>(module->Functions.size()));
      module->Functions.push_back(function);
    } else {
      Global global;
      global.Name = module->Names.add(name);
      global.Type = *type;
      global.IsDeclaration = declaration;
      globals[name] = GlobalId(static_cast<uint32_t>(module->Globals.size()));
      module->Globals.push_back(global);
    }
  }

  // Constants may refer to declarations, so parse them after symbols.
  for (llvm::StringRef line : lines) {
    if (!line.starts_with("constant "))
      continue;
    line = line.drop_front(9);
    size_t nameSpace = line.find(' ');
    if (nameSpace == llvm::StringRef::npos)
      continue;
    llvm::StringRef name = line.take_front(nameSpace);
    line = line.drop_front(nameSpace + 1);
    size_t typeSpace = line.find(' ');
    if (typeSpace == llvm::StringRef::npos)
      continue;
    llvm::StringRef typeEncoded = line.take_front(typeSpace);
    llvm::StringRef valueText = line.drop_front(typeSpace + 1);
    TypeReader typeReader(typeEncoded, *module);
    auto type = typeReader.parse();
    if (!type)
      return type.takeError();
    ConstantReader reader(valueText, *module, functions, globals);
    auto value = reader.parse(*type);
    if (!value)
      return value.takeError();
    module->ExportedConstants.push_back(
        {module->Names.add(name), *type, *value});
  }

  for (llvm::StringRef line : lines) {
    if (!line.starts_with("function-props "))
      continue;
    line = line.drop_front(15);
    llvm::SmallVector<llvm::StringRef, 13> fields;
    line.split(fields, ' ', 13, true);
    if (fields.size() < 13)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed function properties");
    auto found = functions.find(fields[0]);
    if (found == functions.end())
      continue;
    Function &function = module->Functions[found->second.getRawEncoding()];
    uint64_t number = 0;
    fields[1].getAsInteger(10, number);
    function.Link = static_cast<Linkage>(number);
    fields[2].getAsInteger(10, number);
    function.Vis = static_cast<Visibility>(number);
    fields[3].getAsInteger(10, number);
    function.DLLStorage = static_cast<DLLStorageClass>(number);
    fields[4].getAsInteger(10, number);
    function.CC = static_cast<CallingConv>(number);
    function.DsoLocal = fields[5] != "0";
    fields[6].getAsInteger(10, number);
    function.UnnamedAddr = static_cast<uint8_t>(number);
    fields[7].getAsInteger(10, number);
    function.AddressSpace = static_cast<uint32_t>(number);
    auto decodeName = [&](llvm::StringRef field, semir::NameId &name) {
      if (field == "-")
        return;
      std::string decoded;
      if (hexDecode(field, decoded))
        name = module->Names.add(decoded);
    };
    decodeName(fields[8], function.Partition);
    decodeName(fields[9], function.Section);
    decodeName(fields[10], function.Comdat);
    decodeName(fields[11], function.GC);
    decodeName(fields[12], function.Personality);
  }
  for (llvm::StringRef line : lines) {
    if (!line.starts_with("global-props "))
      continue;
    line = line.drop_front(13);
    llvm::SmallVector<llvm::StringRef, 16> fields;
    line.split(fields, ' ', 15, true);
    if (fields.size() < 15)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed global properties");
    auto found = globals.find(fields[0]);
    if (found == globals.end())
      continue;
    Global &global = module->Globals[found->second.getRawEncoding()];
    uint64_t number = 0;
    fields[1].getAsInteger(10, number);
    global.Link = static_cast<Linkage>(number);
    fields[2].getAsInteger(10, number);
    global.Vis = static_cast<Visibility>(number);
    fields[3].getAsInteger(10, number);
    global.DLLStorage = static_cast<DLLStorageClass>(number);
    global.IsConstant = fields[4] != "0";
    global.IsThreadLocal = fields[5] != "0";
    fields[6].getAsInteger(10, number);
    global.TLS = static_cast<TLSModel>(number);
    global.DsoLocal = fields[7] != "0";
    fields[8].getAsInteger(10, number);
    global.UnnamedAddr = static_cast<uint8_t>(number);
    global.ExternallyInitialized = fields[9] != "0";
    fields[10].getAsInteger(10, number);
    global.Alignment = static_cast<uint32_t>(number);
    fields[11].getAsInteger(10, number);
    global.AddressSpace = static_cast<uint32_t>(number);
    if (fields[12] != "-") {
      std::string decoded;
      if (hexDecode(fields[12], decoded))
        global.Section = module->Names.add(decoded);
    }
    if (fields[13] != "-") {
      std::string decoded;
      if (hexDecode(fields[13], decoded))
        global.Comdat = module->Names.add(decoded);
    }
    if (fields[14] != "-") {
      std::string decoded;
      if (hexDecode(fields[14], decoded))
        global.Partition = module->Names.add(decoded);
    }
  }
  for (llvm::StringRef line : lines) {
    if (!line.starts_with("comdat "))
      continue;
    line = line.drop_front(7);
    llvm::SmallVector<llvm::StringRef, 3> fields;
    line.split(fields, ' ', 2, true);
    if (fields.size() < 2)
      continue;
    Comdat comdat;
    comdat.Name = module->Names.add(fields[0]);
    comdat.Kind = module->Names.add(fields[1]);
    module->Comdats.push_back(comdat);
  }
  for (llvm::StringRef line : lines) {
    if (!line.starts_with("alias "))
      continue;
    line = line.drop_front(6);
    llvm::SmallVector<llvm::StringRef, 12> fields;
    line.split(fields, ' ', 11, true);
    if (fields.size() < 12)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed alias record");
    TypeReader typeReader(fields[1], *module);
    auto type = typeReader.parse();
    if (!type)
      return type.takeError();
    Alias alias;
    alias.Name = module->Names.add(fields[0]);
    alias.Type = *type;
    ConstantId aliasee;
    auto function = functions.find(fields[2]);
    if (function != functions.end()) {
      aliasee = module->Constants.addFunction(*type, function->second);
    } else {
      auto global = globals.find(fields[2]);
      if (global == globals.end())
        continue;
      aliasee = module->Constants.addGlobal(*type, global->second);
    }
    alias.Aliasee = module->Values.add(ValueKind::Constant, *type,
                                       aliasee.getRawEncoding());
    uint64_t number = 0;
    fields[3].getAsInteger(10, number);
    alias.Link = static_cast<Linkage>(number);
    fields[4].getAsInteger(10, number);
    alias.Vis = static_cast<Visibility>(number);
    alias.IsIFunc = fields[5] != "0";
    alias.DsoLocal = fields[6] != "0";
    fields[7].getAsInteger(10, number);
    alias.UnnamedAddr = static_cast<uint8_t>(number);
    fields[8].getAsInteger(10, number);
    alias.DLLStorage = static_cast<DLLStorageClass>(number);
    alias.IsThreadLocal = fields[9] != "0";
    fields[10].getAsInteger(10, number);
    alias.TLS = static_cast<TLSModel>(number);
    if (fields[11] != "-") {
      std::string decoded;
      if (hexDecode(fields[11], decoded))
        alias.Partition = module->Names.add(decoded);
    }
    module->Aliases.push_back(alias);
  }

  // Attributes last so their owners exist.
  for (llvm::StringRef line : lines) {
    if (!line.starts_with("attr "))
      continue;
    llvm::SmallVector<llvm::StringRef, 8> fields;
    line.split(fields, ' ', 7, true);
    if (fields.size() < 7)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed interface attribute");
    llvm::StringRef ownerKind = fields[1];
    llvm::StringRef ownerName = fields[2];
    llvm::StringRef slot = fields[3];
    llvm::StringRef kind = fields[4];
    llvm::StringRef name = fields[5];
    uint64_t valueLength = 0;
    if (fields[6].getAsInteger(10, valueLength))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed attribute length");
    llvm::StringRef value = fields.size() > 7 ? fields[7] : llvm::StringRef();
    if (value.size() > valueLength)
      value = value.take_front(valueLength);
    Attribute attribute;
    if (kind == "e") {
      attribute.Kind = AttributeKind::Enum;
      attribute.Name = module->Names.add(name);
    } else if (kind == "i") {
      attribute.Kind = AttributeKind::Integer;
      attribute.Name = module->Names.add(name);
      if (value.getAsInteger(10, attribute.Value))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed integer attribute");
    } else if (kind == "t") {
      attribute.Kind = AttributeKind::Type;
      attribute.Name = module->Names.add(name);
      TypeReader typeReader(value, *module);
      auto type = typeReader.parse();
      if (!type)
        return type.takeError();
      attribute.Type = *type;
    } else if (kind == "s") {
      std::string decoded;
      if (!hexDecode(value, decoded))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed string attribute");
      attribute.Kind = AttributeKind::String;
      attribute.Name = module->Names.add(decoded);
    } else if (kind == "m" || kind == "c" || kind == "n" || kind == "A" ||
               kind == "S" || kind == "D" || kind == "O") {
      uint64_t number = 0;
      if (value.getAsInteger(10, number))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed attribute payload");
      attribute.Name = module->Names.add(name);
      if (kind == "m") {
        attribute.Kind = AttributeKind::Memory;
        attribute.Data0 = static_cast<uint32_t>(number);
      } else if (kind == "c") {
        attribute.Kind = AttributeKind::Captures;
        attribute.Data0 = static_cast<uint32_t>(number);
      } else if (kind == "n") {
        attribute.Kind = AttributeKind::NoFPClass;
        attribute.Data0 = static_cast<uint32_t>(number);
      } else {
        attribute.Value = number;
        attribute.Kind = kind == "A"   ? AttributeKind::Alignment
                         : kind == "S" ? AttributeKind::StackAlignment
                         : kind == "D" ? AttributeKind::Dereferenceable
                                       : AttributeKind::DereferenceableOrNull;
      }
    } else if (kind == "a" || kind == "v") {
      llvm::SmallVector<llvm::StringRef, 2> parts;
      value.split(parts, ';');
      uint64_t first = 0;
      if (parts[0].getAsInteger(10, first))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed attribute argument");
      attribute.Name = module->Names.add(name);
      attribute.Value = first;
      attribute.Kind =
          kind == "a" ? AttributeKind::AllocSize : AttributeKind::VScaleRange;
      if (parts.size() > 1) {
        uint64_t second = 0;
        if (parts[1].getAsInteger(10, second))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed attribute argument");
        attribute.Values.push_back(second);
      }
    } else if (kind == "r") {
      llvm::StringRef typePart = value;
      llvm::StringRef textPart;
      size_t semicolon = value.find(';');
      if (semicolon != llvm::StringRef::npos) {
        typePart = value.take_front(semicolon);
        textPart = value.drop_front(semicolon + 1);
      }
      attribute.Kind = AttributeKind::Range;
      attribute.Name = module->Names.add(name);
      TypeReader typeReader(typePart, *module);
      auto type = typeReader.parse();
      if (!type)
        return type.takeError();
      attribute.Type = *type;
      attribute.Text = module->Names.add(textPart);
    } else if (kind == "k") {
      std::string decoded;
      if (!hexDecode(value, decoded))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed string attribute");
      attribute.Kind = AttributeKind::AllocKind;
      attribute.Name = module->Names.add(name);
      attribute.Text = module->Names.add(decoded);
    } else if (kind == "E") {
      attribute.Name = module->Names.add(name);
      attribute.Kind = AttributeKind::ElementType;
      TypeReader typeReader(value, *module);
      auto type = typeReader.parse();
      if (!type)
        return type.takeError();
      attribute.Type = *type;
    } else if (kind == "N" || kind == "F") {
      std::string decoded;
      if (!hexDecode(value, decoded))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed attribute text");
      attribute.Name = module->Names.add(name);
      attribute.Kind = kind == "N" ? AttributeKind::Initializes
                                   : AttributeKind::DenormalFPEnv;
      attribute.Text = module->Names.add(decoded);
    } else if (kind == "U") {
      attribute.Name = module->Names.add(name);
      attribute.Kind = AttributeKind::UWTable;
      if (value.getAsInteger(10, attribute.Value))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed uwtable attribute");
    } else if (kind == "J") {
      attribute.Name = module->Names.add(name);
      attribute.Kind = AttributeKind::DeadOnReturn;
      llvm::StringRef presentText;
      llvm::StringRef bytesText;
      std::tie(presentText, bytesText) = value.split(';');
      uint64_t present = 0;
      uint64_t bytes = 0;
      if (presentText.getAsInteger(10, present) ||
          bytesText.getAsInteger(10, bytes))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed dead_on_return attribute");
      attribute.Value = bytes;
      if (present != 0)
        attribute.Values.push_back(1);
    } else if (kind == "B" || kind == "b" || kind == "R" || kind == "P" ||
               kind == "I") {
      attribute.Name = module->Names.add(name);
      attribute.Kind = kind == "B"   ? AttributeKind::ByVal
                       : kind == "b" ? AttributeKind::ByRef
                       : kind == "R" ? AttributeKind::StructRet
                       : kind == "P" ? AttributeKind::Preallocated
                                     : AttributeKind::InAlloca;
      TypeReader typeReader(value, *module);
      auto type = typeReader.parse();
      if (!type)
        return type.takeError();
      attribute.Type = *type;
    } else {
      continue;
    }
    AttributeId attributeId = module->Attributes.add(attribute);
    if (ownerKind == "function") {
      auto it = functions.find(ownerName);
      if (it == functions.end())
        continue;
      Function &function = module->Functions[it->second.getRawEncoding()];
      if (slot == "return")
        function.ReturnAttributes.push_back(attributeId);
      else if (slot == "function")
        function.Attributes.push_back(attributeId);
      else if (slot.starts_with("param")) {
        uint64_t index = 0;
        if (slot.drop_front(5).getAsInteger(10, index))
          continue;
        if (function.ParamAttributes.size() <= index)
          function.ParamAttributes.resize(index + 1);
        function.ParamAttributes[index].push_back(attributeId);
      }
    } else if (ownerKind == "global" && slot == "global") {
      auto it = globals.find(ownerName);
      if (it == globals.end())
        continue;
      module->Globals[it->second.getRawEncoding()].Attributes.push_back(
          attributeId);
    }
  }

  return std::unique_ptr<Module>(std::move(module));
}

} // namespace pllvm::semir
