// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/Interface.h"

#include "pllvm/Support/Mangling.h"
#include "pllvm/Support/Version.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Config/llvm-config.h"

#include <utility>

namespace pllvm::semir {

static bool hexDecode(llvm::StringRef Text, std::string &Bytes) {
  // Interface byte strings always encode whole bytes. LLVM's decoder accepts
  // an odd number of digits by padding the first nibble, which is not a valid
  // interface encoding.
  if (Text.size() % 2 != 0)
    return false;
  return llvm::tryGetFromHex(Text, Bytes);
}

static void appendLength(std::string &Out, llvm::StringRef Text) {
  Out += std::to_string(Text.size());
  Out += ":";
  Out += Text.str();
}

static void writeType(const Module &Module, TypeId TypeIdValue,
                      llvm::raw_ostream &Os) {
  if (!TypeIdValue.isValid()) {
    Os << "v";
    return;
  }
  const Type &Record = Module.Types.get(TypeIdValue);
  switch (Record.Kind) {
  case TypeKind::Void:
    Os << "v";
    break;
  case TypeKind::Integer:
    Os << "i" << Record.Data0;
    break;
  case TypeKind::Byte:
    Os << "b" << Record.Data0;
    break;
  case TypeKind::X86AMX:
    Os << "A";
    break;
  case TypeKind::Float:
    Os << "f" << Record.Data0;
    break;
  case TypeKind::Pointer:
    Os << "p" << Record.Data1;
    break;
  case TypeKind::Array:
    Os << "a" << Record.Data1 << "_";
    writeType(Module, TypeId(Record.Data0), Os);
    break;
  case TypeKind::Vector:
    Os << ((Record.Flags & 1) ? "X" : "x") << Record.Data1 << "_";
    writeType(Module, TypeId(Record.Data0), Os);
    break;
  case TypeKind::Struct: {
    NameId Name(Record.Data2);
    if (Name.isValid() && !Module.Names.get(Name).empty()) {
      NameId ModuleId(Record.Data3);
      llvm::StringRef DefiningModule = ModuleId.isValid()
                                           ? Module.Names.get(ModuleId)
                                           : llvm::StringRef(Module.ModulePath);
      Os << "n{" << DefiningModule << "," << Module.Names.get(Name) << "}";
      break;
    }
    Os << ((Record.Flags & 1) != 0 ? "<{" : "{");
    for (TypeId Field : Module.Types.getTypeList(Record.Data0, Record.Data1)) {
      writeType(Module, Field, Os);
      Os << ",";
    }
    Os << ((Record.Flags & 1) != 0 ? "}>" : "}");
    break;
  }
  case TypeKind::Function:
    Os << "F";
    writeType(Module, TypeId(Record.Data0), Os);
    Os << "(";
    for (TypeId Parameter :
         Module.Types.getTypeList(Record.Data1, Record.Data2)) {
      writeType(Module, Parameter, Os);
      Os << ",";
    }
    Os << ")";
    if ((Record.Flags & 1) != 0)
      Os << "...";
    break;
  case TypeKind::Label:
    Os << "l";
    break;
  case TypeKind::Token:
    Os << "t";
    break;
  case TypeKind::Metadata:
    Os << "m";
    break;
  case TypeKind::TargetExt: {
    Os << "e{" << Module.Names.get(NameId(Record.Data0)) << "}";
    if (Record.Data2 == 0 && Record.Reserved == 0)
      break;
    Os << "(";
    for (TypeId Parameter :
         Module.Types.getTypeList(Record.Data1, Record.Data2)) {
      writeType(Module, Parameter, Os);
      Os << ",";
    }
    Os << ")(";
    for (uint32_t Value : Module.Types.getTargetExtIntegers(TypeIdValue))
      Os << Value << ",";
    Os << ")";
    break;
  }
  }
}

static std::string typeText(const Module &Module, TypeId Type) {
  std::string Text;
  llvm::raw_string_ostream Os(Text);
  writeType(Module, Type, Os);
  Os.flush();
  return Text;
}

static void writeTypeBody(const Module &Module, TypeId TypeIdValue,
                          llvm::raw_ostream &Os) {
  const Type &Record = Module.Types.get(TypeIdValue);
  if (Record.Kind != TypeKind::Struct) {
    writeType(Module, TypeIdValue, Os);
    return;
  }
  if ((Record.Flags & 2) != 0) {
    Os << "opaque";
    return;
  }
  Os << ((Record.Flags & 1) != 0 ? "<{" : "{");
  for (TypeId Field : Module.Types.getTypeList(Record.Data0, Record.Data1)) {
    writeType(Module, Field, Os);
    Os << ",";
  }
  Os << ((Record.Flags & 1) != 0 ? "}>" : "}");
}

static std::string encodeConstant(const Module &Module, ConstantId Id) {
  const Constant &Constant = Module.Constants.get(Id);
  switch (Constant.Kind) {
  case ConstantKind::Integer: {
    const llvm::APInt &Value = Module.Constants.getInteger(Id);
    llvm::SmallString<64> Bits;
    Value.toString(Bits, 16, false);
    return "i" + std::to_string(Value.getBitWidth()) + ":" + Bits.str().str();
  }
  case ConstantKind::Float: {
    llvm::APInt Bits = Module.Constants.getFloat(Id).bitcastToAPInt();
    llvm::SmallString<64> Text;
    Bits.toString(Text, 16, false);
    return "d" + std::to_string(Bits.getBitWidth()) + ":" + Text.str().str();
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
    return "s" +
           llvm::toHex(Module.Constants.getString(Id), /*LowerCase=*/true);
  case ConstantKind::Splat: {
    llvm::ArrayRef<ConstantId> Elements = Module.Constants.getElements(Id);
    std::string Result = "S" + std::to_string(Elements.size()) + ":";
    for (ConstantId Element : Elements)
      appendLength(Result, encodeConstant(Module, Element));
    return Result;
  }
  case ConstantKind::List:
  case ConstantKind::Array:
  case ConstantKind::Struct:
  case ConstantKind::Vector: {
    char Prefix =
        Constant.Kind == ConstantKind::List
            ? 'l'
            : (Constant.Kind == ConstantKind::Array
                   ? 'a'
                   : (Constant.Kind == ConstantKind::Struct ? 't' : 'v'));
    llvm::ArrayRef<ConstantId> Elements = Module.Constants.getElements(Id);
    std::string Result =
        std::string(1, Prefix) + std::to_string(Elements.size()) + ":";
    for (ConstantId Element : Elements)
      appendLength(Result, encodeConstant(Module, Element));
    return Result;
  }
  case ConstantKind::Global: {
    const Global &Global = Module.Globals[Constant.Data0];
    std::string Name = Module.Names.get(Global.Name).str();
    return "g" + std::to_string(Name.size()) + ":" + Name;
  }
  case ConstantKind::Function: {
    const Function &Function = Module.Functions[Constant.Data0];
    std::string Name = Module.Names.get(Function.Name).str();
    return "n" + std::to_string(Name.size()) + ":" + Name;
  }
  case ConstantKind::BlockAddress: {
    llvm::StringRef Function = Module.Names.get(NameId(Constant.Data0));
    llvm::StringRef Block = Module.Names.get(NameId(Constant.Data1));
    std::string Result =
        "b" + std::to_string(Function.size()) + ":" + Function.str();
    Result += std::to_string(Block.size()) + ":" + Block.str();
    return Result;
  }
  case ConstantKind::Alias:
  case ConstantKind::TokenNone:
    return "T";
  case ConstantKind::InlineAsm:
    return "z";
  case ConstantKind::Expr: {
    llvm::ArrayRef<ConstantId> Operands = Module.Constants.getElements(Id);
    std::string Result = "x" + std::to_string(Constant.Data0) + ":" +
                         std::to_string(Constant.Data3) + ":" +
                         std::to_string(Constant.Data4) + ":" +
                         std::to_string(Operands.size()) + ":" +
                         std::to_string(Constant.HasRange ? 1 : 0) + ":" +
                         std::to_string(Constant.RangeStart) + ":" +
                         std::to_string(Constant.RangeEnd) + ":";
    for (ConstantId Operand : Operands) {
      appendLength(Result,
                   typeText(Module, Module.Constants.get(Operand).Type));
      appendLength(Result, encodeConstant(Module, Operand));
    }
    return Result;
  }
  }
  return "z";
}

static void writeAttribute(const Module &Module, const Attribute &Attribute,
                           llvm::StringRef OwnerKind, llvm::StringRef OwnerName,
                           llvm::StringRef Slot, llvm::raw_ostream &Os) {
  char Kind = 'e';
  std::string Name = Module.Names.get(Attribute.Name).str();
  std::string Value;
  switch (Attribute.Kind) {
  case AttributeKind::Enum:
    Kind = 'e';
    break;
  case AttributeKind::String:
    Kind = 's';
    Value = llvm::toHex(Name, /*LowerCase=*/true);
    Name = "-";
    break;
  case AttributeKind::Integer:
    Kind = 'i';
    Value = std::to_string(Attribute.Value);
    break;
  case AttributeKind::Type:
    Kind = 't';
    Value = typeText(Module, Attribute.Type);
    break;
  case AttributeKind::Memory:
    Kind = 'm';
    Value = std::to_string(Attribute.Data0);
    break;
  case AttributeKind::Captures:
    Kind = 'c';
    Value = std::to_string(Attribute.Data0);
    break;
  case AttributeKind::AllocSize:
    Kind = 'a';
    Value = std::to_string(Attribute.Value);
    if (!Attribute.Values.empty())
      Value += ";" + std::to_string(Attribute.Values[0]);
    break;
  case AttributeKind::Range:
    Kind = 'r';
    Value = typeText(Module, Attribute.Type) + ";" +
            Module.Names.get(Attribute.Text).str();
    break;
  case AttributeKind::VScaleRange:
    Kind = 'v';
    Value = std::to_string(Attribute.Value);
    if (!Attribute.Values.empty())
      Value += ";" + std::to_string(Attribute.Values[0]);
    break;
  case AttributeKind::AllocKind:
    Kind = 'k';
    Value = llvm::toHex(Module.Names.get(Attribute.Text), /*LowerCase=*/true);
    break;
  case AttributeKind::NoFPClass:
    Kind = 'n';
    Value = std::to_string(Attribute.Data0);
    break;
  case AttributeKind::Alignment:
    Kind = 'A';
    Value = std::to_string(Attribute.Value);
    break;
  case AttributeKind::StackAlignment:
    Kind = 'S';
    Value = std::to_string(Attribute.Value);
    break;
  case AttributeKind::Dereferenceable:
    Kind = 'D';
    Value = std::to_string(Attribute.Value);
    break;
  case AttributeKind::DereferenceableOrNull:
    Kind = 'O';
    Value = std::to_string(Attribute.Value);
    break;
  case AttributeKind::ByVal:
    Kind = 'B';
    Value = typeText(Module, Attribute.Type);
    break;
  case AttributeKind::ByRef:
    Kind = 'b';
    Value = typeText(Module, Attribute.Type);
    break;
  case AttributeKind::StructRet:
    Kind = 'R';
    Value = typeText(Module, Attribute.Type);
    break;
  case AttributeKind::Preallocated:
    Kind = 'P';
    Value = typeText(Module, Attribute.Type);
    break;
  case AttributeKind::InAlloca:
    Kind = 'I';
    Value = typeText(Module, Attribute.Type);
    break;
  case AttributeKind::ElementType:
    Kind = 'E';
    Value = typeText(Module, Attribute.Type);
    break;
  case AttributeKind::Initializes:
    Kind = 'N';
    Value = llvm::toHex(Module.Names.get(Attribute.Text), /*LowerCase=*/true);
    break;
  case AttributeKind::UWTable:
    Kind = 'U';
    Value = std::to_string(Attribute.Value);
    break;
  case AttributeKind::DenormalFPEnv:
    Kind = 'F';
    Value = llvm::toHex(Module.Names.get(Attribute.Text), /*LowerCase=*/true);
    break;
  case AttributeKind::DeadOnReturn:
    Kind = 'J';
    Value = std::string(Attribute.Values.empty() ? "0;" : "1;") +
            std::to_string(Attribute.Value);
    break;
  }
  Os << "attr " << OwnerKind << " " << OwnerName << " " << Slot << " " << Kind
     << " " << Name << " " << Value.size() << " " << Value << "\n";
}

static void writeAttributes(const Module &Module, llvm::StringRef OwnerKind,
                            llvm::StringRef OwnerName,
                            llvm::ArrayRef<AttributeId> Attributes,
                            llvm::StringRef Slot, llvm::raw_ostream &Os) {
  for (AttributeId Id : Attributes)
    writeAttribute(Module, Module.Attributes.get(Id), OwnerKind, OwnerName,
                   Slot, Os);
}

void writeInterface(const Module &Module, llvm::StringRef ModulePath,
                    llvm::StringRef Target, llvm::StringRef DataLayout,
                    llvm::StringRef Configuration, llvm::raw_ostream &Os) {
  Os << "pllvm-interface " << InterfaceVersion << "\n";
  llvm::StringRef PackageName = Module.ModulePath.empty()
                                    ? llvm::StringRef(ModulePath)
                                    : llvm::StringRef(Module.ModulePath);
  if (size_t Dot = PackageName.find('.'); Dot != llvm::StringRef::npos)
    PackageName = PackageName.take_front(Dot);
  Os << "package " << PackageName << "\n";
  Os << "module " << ModulePath << "\n";
  Os << "pllvm-version " << pllvm::version() << "\n";
  Os << "llvm-version " << LLVM_VERSION_MAJOR << "\n";
  Os << "llvm-version-full " << LLVM_VERSION_STRING << "\n";
  Os << "target " << Target << "\n";
  Os << "datalayout " << DataLayout << "\n";
  Os << "config " << Configuration << "\n";
  Os << "mangling " << ManglingVersion << "\n";
  auto IsVisibleFunction = [&](const Function &Function) {
    if (Function.IsPlaceholder || Function.IsImported ||
        Function.Link == Linkage::Internal || Function.Link == Linkage::Private)
      return false;
    return !Function.IsDeclaration || Function.IsExported;
  };
  auto IsVisibleGlobal = [&](const Global &Global) {
    if (Global.IsImported || Global.Link == Linkage::Internal ||
        Global.Link == Linkage::Private)
      return false;
    return !Global.IsDeclaration || Global.IsExported;
  };
  for (const std::string &Path : Module.ImportPaths)
    Os << "imports " << Path << "\n";
  Os << "cache-hash " << llvm::utohexstr(Module.CacheHash) << "\n";
  for (const ExportedType &Type : Module.ExportedTypes) {
    Os << "type " << Module.Names.get(Type.Name) << " ";
    writeTypeBody(Module, Type.Type, Os);
    Os << "\n";
    llvm::ArrayRef<NameId> FieldNames =
        Module.Types.getStructFieldNames(Type.Type);
    if (!FieldNames.empty()) {
      Os << "fields " << Module.Names.get(Type.Name);
      for (NameId Field : FieldNames) {
        Os << ' ';
        if (Field.isValid())
          Os << Module.Names.get(Field);
        else
          Os << '-';
      }
      Os << "\n";
    }
  }
  for (const MetaItem &Item : Module.MetaItems) {
    llvm::StringRef Kind = "function";
    if (Item.Kind == MetaItemKind::Template)
      Kind = "template";
    else if (Item.Kind == MetaItemKind::ProcMacro)
      Kind = "proc_macro";
    else if (Item.Kind == MetaItemKind::Macro)
      Kind = "macro";
    Os << "meta " << Kind << " " << Module.Names.get(Item.Name) << " "
       << llvm::toHex(Item.Text, /*LowerCase=*/true) << " "
       << (Item.HasFastMathDefaults ? 1 : 0) << " " << Item.FastMathFlags
       << "\n";
  }
  for (const semir::Module::InlineFunction &Inline : Module.InlineFunctions)
    Os << "inline " << Module.Names.get(Inline.Name) << " "
       << llvm::toHex(Inline.Text, /*LowerCase=*/true) << "\n";
  for (const ExportedConstant &Constant : Module.ExportedConstants) {
    Os << "constant " << Module.Names.get(Constant.Name) << " "
       << typeText(Module, Constant.Type) << " "
       << encodeConstant(Module, Constant.Value) << "\n";
  }
  for (const Function &Function : Module.Functions) {
    if (!IsVisibleFunction(Function))
      continue;
    Os << (Function.IsDeclaration ? "declare function " : "function ")
       << Module.Names.get(Function.Name) << " ";
    writeType(Module, Function.Type, Os);
    Os << "\n";
  }
  for (const Global &Global : Module.Globals) {
    if (!IsVisibleGlobal(Global))
      continue;
    Os << (Global.IsDeclaration ? "declare global " : "global ")
       << Module.Names.get(Global.Name) << " ";
    writeType(Module, Global.Type, Os);
    Os << "\n";
  }
  for (const Function &Function : Module.Functions) {
    if (!IsVisibleFunction(Function))
      continue;
    if (Function.IsDeclaration && Function.Link == Linkage::External &&
        Function.Vis == Visibility::Default &&
        Function.DLLStorage == DLLStorageClass::Default &&
        Function.CC == CallingConv::C && !Function.DsoLocal &&
        Function.UnnamedAddr == 0 && Function.AddressSpace == 0 &&
        !Function.Partition.isValid())
      continue;
    Os << "function-props " << Module.Names.get(Function.Name) << " "
       << static_cast<unsigned>(Function.Link) << " "
       << static_cast<unsigned>(Function.Vis) << " "
       << static_cast<unsigned>(Function.DLLStorage) << " "
       << static_cast<unsigned>(Function.CC) << " "
       << (Function.DsoLocal ? 1 : 0) << " "
       << static_cast<unsigned>(Function.UnnamedAddr) << " "
       << Function.AddressSpace << " "
       << (Function.Partition.isValid()
               ? llvm::toHex(Module.Names.get(Function.Partition),
                             /*LowerCase=*/true)
               : std::string("-"))
       << " "
       << (Function.Section.isValid()
               ? llvm::toHex(Module.Names.get(Function.Section),
                             /*LowerCase=*/true)
               : std::string("-"))
       << " "
       << (Function.Comdat.isValid()
               ? llvm::toHex(Module.Names.get(Function.Comdat),
                             /*LowerCase=*/true)
               : std::string("-"))
       << " "
       << (Function.GC.isValid()
               ? llvm::toHex(Module.Names.get(Function.GC), /*LowerCase=*/true)
               : std::string("-"))
       << " "
       << (Function.PersonalityIsNull
               ? std::string("null")
               : (Function.Personality.isValid()
                      ? llvm::toHex(Module.Names.get(Function.Personality),
                                    /*LowerCase=*/true)
                      : std::string("-")))
       << "\n";
  }
  for (const Global &Global : Module.Globals) {
    if (!IsVisibleGlobal(Global))
      continue;
    if (Global.IsDeclaration && Global.Link == Linkage::External &&
        Global.Vis == Visibility::Default &&
        Global.DLLStorage == DLLStorageClass::Default && !Global.IsConstant &&
        !Global.IsThreadLocal && !Global.DsoLocal && Global.UnnamedAddr == 0 &&
        !Global.ExternallyInitialized && Global.Alignment == 0 &&
        Global.AddressSpace == 0 && !Global.Section.isValid() &&
        !Global.Comdat.isValid() && !Global.Partition.isValid() &&
        Global.SanitizerMetadata == 0 && Global.CodeModel < 0)
      continue;
    Os << "global-props " << Module.Names.get(Global.Name) << " "
       << static_cast<unsigned>(Global.Link) << " "
       << static_cast<unsigned>(Global.Vis) << " "
       << static_cast<unsigned>(Global.DLLStorage) << " "
       << (Global.IsConstant ? 1 : 0) << " " << (Global.IsThreadLocal ? 1 : 0)
       << " " << static_cast<unsigned>(Global.TLS) << " "
       << (Global.DsoLocal ? 1 : 0) << " "
       << static_cast<unsigned>(Global.UnnamedAddr) << " "
       << (Global.ExternallyInitialized ? 1 : 0) << " " << Global.Alignment
       << " " << Global.AddressSpace << " "
       << (Global.Section.isValid()
               ? llvm::toHex(Module.Names.get(Global.Section),
                             /*LowerCase=*/true)
               : std::string("-"))
       << " "
       << (Global.Comdat.isValid()
               ? llvm::toHex(Module.Names.get(Global.Comdat),
                             /*LowerCase=*/true)
               : std::string("-"))
       << " "
       << (Global.Partition.isValid()
               ? llvm::toHex(Module.Names.get(Global.Partition),
                             /*LowerCase=*/true)
               : std::string("-"))
       << " " << static_cast<unsigned>(Global.SanitizerMetadata) << " "
       << (Global.CodeModel < 0 ? std::string("-")
                                : std::to_string(Global.CodeModel))
       << "\n";
  }
  for (const Alias &Alias : Module.Aliases) {
    if (Alias.IsImported || Alias.Link == Linkage::Internal ||
        Alias.Link == Linkage::Private)
      continue;
    llvm::StringRef Aliasee;
    if (Alias.Aliasee.isValid()) {
      const Value &Value = Module.Values.get(Alias.Aliasee);
      if (Value.Kind == ValueKind::Constant) {
        const Constant &Constant = Module.Constants.get(ConstantId(Value.Data));
        if (Constant.Kind == ConstantKind::Function)
          Aliasee = Module.Names.get(Module.Functions[Constant.Data0].Name);
        else if (Constant.Kind == ConstantKind::Global)
          Aliasee = Module.Names.get(Module.Globals[Constant.Data0].Name);
      }
    }
    Os << "alias " << Module.Names.get(Alias.Name) << " "
       << typeText(Module, Alias.Type) << " " << Aliasee << " "
       << static_cast<unsigned>(Alias.Link) << " "
       << static_cast<unsigned>(Alias.Vis) << " " << (Alias.IsIFunc ? 1 : 0)
       << " " << (Alias.DsoLocal ? 1 : 0) << " "
       << static_cast<unsigned>(Alias.UnnamedAddr) << " "
       << static_cast<unsigned>(Alias.DLLStorage) << " "
       << (Alias.IsThreadLocal ? 1 : 0) << " "
       << static_cast<unsigned>(Alias.TLS) << " "
       << (Alias.Partition.isValid()
               ? llvm::toHex(Module.Names.get(Alias.Partition),
                             /*LowerCase=*/true)
               : std::string("-"))
       << "\n";
  }
  for (const Comdat &Comdat : Module.Comdats)
    Os << "comdat " << Module.Names.get(Comdat.Name) << " "
       << Module.Names.get(Comdat.Kind) << "\n";

  for (const Function &Function : Module.Functions) {
    if (!IsVisibleFunction(Function))
      continue;
    llvm::StringRef Name = Module.Names.get(Function.Name);
    writeAttributes(Module, "function", Name, Function.ReturnAttributes,
                    "return", Os);
    writeAttributes(Module, "function", Name, Function.Attributes, "function",
                    Os);
    for (size_t I = 0; I != Function.ParamAttributes.size(); ++I)
      writeAttributes(Module, "function", Name, Function.ParamAttributes[I],
                      ("param" + llvm::Twine(I)).str(), Os);
    auto WriteTarget = [&](NameId Value, llvm::StringRef AttributeName) {
      if (!Value.isValid() || Module.Names.get(Value).empty())
        return;
      std::string Encoded =
          llvm::toHex((AttributeName + "=" + Module.Names.get(Value)).str(),
                      /*LowerCase=*/true);
      Os << "attr function " << Name << " function s - " << Encoded.size()
         << " " << Encoded << "\n";
    };
    WriteTarget(Function.TargetCpu, "target-cpu");
    WriteTarget(Function.TargetFeatures, "target-features");
    WriteTarget(Function.TuneCpu, "tune-cpu");
  }
  for (const Global &Global : Module.Globals) {
    if (!IsVisibleGlobal(Global))
      continue;
    writeAttributes(Module, "global", Module.Names.get(Global.Name),
                    Global.Attributes, "global", Os);
  }
}

bool interfaceIsCompatible(llvm::StringRef Header, llvm::StringRef ModulePath,
                           llvm::StringRef Target, llvm::StringRef DataLayout,
                           llvm::StringRef Configuration,
                           bool RequireConfiguration) {
  llvm::SmallVector<llvm::StringRef, 16> Lines;
  Header.split(Lines, "\n");
  if (Lines.empty() ||
      Lines[0] != ("pllvm-interface " + llvm::Twine(InterfaceVersion)).str())
    return false;
  const std::string ExpectedMangling =
      ("mangling " + llvm::Twine(ManglingVersion)).str();
  bool SawModule = false;
  bool SawTarget = false;
  bool SawDataLayout = false;
  bool SawConfiguration = false;
  bool SawMangling = false;
  for (llvm::StringRef Line : Lines) {
    if (Line.starts_with("module ")) {
      if (!ModulePath.empty() && Line.drop_front(7) != ModulePath)
        return false;
      SawModule = true;
    } else if (Line.starts_with("target ") && Line.drop_front(7) == Target) {
      SawTarget = true;
    } else if (Line.starts_with("datalayout ") &&
               Line.drop_front(11) == DataLayout) {
      SawDataLayout = true;
    } else if (Line.starts_with("config ") &&
               Line.drop_front(7) == Configuration) {
      SawConfiguration = true;
    } else if (Line == ExpectedMangling) {
      SawMangling = true;
    } else if (Line.starts_with("llvm-version ")) {
      unsigned Major = 0;
      if (Line.drop_front(13).getAsInteger(10, Major) ||
          Major != LLVM_VERSION_MAJOR)
        return false;
    }
  }
  return SawModule && SawTarget && SawDataLayout && SawMangling &&
         (SawConfiguration || !RequireConfiguration);
}
namespace {

/// Named struct lookups performed while reading one interface. Struct
/// references are repeated in signatures and constants, so remember the result
/// of each (name, defining module) pair instead of rescanning the type list.
using NamedTypeCache = llvm::DenseMap<std::pair<uint32_t, uint32_t>, TypeId>;

class TypeReader {
public:
  TypeReader(llvm::StringRef Text, Module &Module, NamedTypeCache &NamedTypes)
      : Text(Text), M(Module), NamedTypes(NamedTypes) {}

  llvm::Expected<TypeId> parse() {
    if (Position >= Text.size())
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "unexpected end of interface type");
    char Kind = Text[Position++];
    switch (Kind) {
    case 'v':
      return M.VoidType;
    case 'i': {
      uint64_t Bits = 0;
      if (llvm::Error Error = parseNumber(Bits))
        return Error;
      return M.Types.addInteger(static_cast<unsigned>(Bits));
    }
    case 'b': {
      uint64_t Bits = 0;
      if (llvm::Error Error = parseNumber(Bits))
        return Error;
      return M.Types.addByte(static_cast<unsigned>(Bits));
    }
    case 'A':
      return M.Types.addX86AMX();
    case 'f': {
      uint64_t Value = 0;
      if (llvm::Error Error = parseNumber(Value))
        return Error;
      return M.Types.addFloat(static_cast<FloatKind>(Value));
    }
    case 'p': {
      uint64_t AddressSpace = 0;
      if (llvm::Error Error = parseNumber(AddressSpace))
        return Error;
      return M.Types.addPointer(static_cast<unsigned>(AddressSpace));
    }
    case 'a':
    case 'x':
    case 'X': {
      uint64_t Count = 0;
      if (llvm::Error Error = parseNumber(Count))
        return Error;
      if (Position >= Text.size() || Text[Position++] != '_')
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed interface aggregate");
      auto Element = parse();
      if (!Element)
        return Element.takeError();
      if (Kind == 'a')
        return M.Types.addArray(*Element, Count);
      return M.Types.addVector(*Element, Count, Kind == 'X');
    }
    case '{': {
      llvm::SmallVector<TypeId, 0> Fields;
      if (llvm::Error Error = parseFields('}', Fields))
        return Error;
      return M.Types.addStruct(Fields, false, NameId());
    }
    case '<': {
      if (Position >= Text.size() || Text[Position++] != '{')
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed packed struct");
      llvm::SmallVector<TypeId, 0> Fields;
      if (llvm::Error Error = parseFields('}', Fields))
        return Error;
      if (Position >= Text.size() || Text[Position++] != '>')
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed packed struct");
      return M.Types.addStruct(Fields, true, NameId());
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
      llvm::StringRef Name = readUntil('}');
      llvm::SmallVector<TypeId, 0> Parameters;
      llvm::SmallVector<uint32_t, 0> Integers;
      if (Position < Text.size() && Text[Position] == '(') {
        ++Position;
        while (Position < Text.size() && Text[Position] != ')') {
          auto Parameter = parse();
          if (!Parameter)
            return Parameter.takeError();
          Parameters.push_back(*Parameter);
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
          uint64_t Value = 0;
          if (llvm::Error Error = parseNumber(Value))
            return Error;
          Integers.push_back(static_cast<uint32_t>(Value));
          if (Position < Text.size() && Text[Position] == ',')
            ++Position;
          else
            break;
        }
        if (Position < Text.size() && Text[Position] == ')')
          ++Position;
      }
      return M.Types.addTargetExt(M.Names.add(Name), Parameters, Integers);
    }
    case 'n': {
      llvm::StringRef Contents = readUntil('}');
      size_t Comma = Contents.find(',');
      llvm::StringRef DefiningModule = Comma == llvm::StringRef::npos
                                           ? llvm::StringRef()
                                           : Contents.take_front(Comma);
      llvm::StringRef Name = Comma == llvm::StringRef::npos
                                 ? Contents
                                 : Contents.drop_front(Comma + 1);
      return getNamedType(Name, DefiningModule);
    }
    case 'F': {
      auto Result = parse();
      if (!Result)
        return Result.takeError();
      if (Position >= Text.size() || Text[Position++] != '(')
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed function type");
      llvm::SmallVector<TypeId, 0> Parameters;
      while (Position < Text.size() && Text[Position] != ')') {
        auto Parameter = parse();
        if (!Parameter)
          return Parameter.takeError();
        Parameters.push_back(*Parameter);
        if (Position < Text.size() && Text[Position] == ',')
          ++Position;
        else
          break;
      }
      if (Position < Text.size() && Text[Position] == ')')
        ++Position;
      bool VarArg = false;
      if (Text.substr(Position).starts_with("...")) {
        VarArg = true;
        Position += 3;
      }
      return M.Types.addFunction(*Result, Parameters, VarArg);
    }
    default:
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "unknown interface type");
    }
  }

  TypeId getNamedType(llvm::StringRef Name,
                      llvm::StringRef DefiningModule = {}) {
    NameId LocalName = M.Names.add(Name);
    NameId ModuleId =
        DefiningModule.empty() ? NameId() : M.Names.add(DefiningModule);
    auto Key =
        std::make_pair(LocalName.getRawEncoding(), ModuleId.getRawEncoding());
    auto It = NamedTypes.find(Key);
    if (It != NamedTypes.end())
      return It->second;
    TypeId Result = findOrCreateNamedType(LocalName, ModuleId);
    NamedTypes.insert({Key, Result});
    return Result;
  }

private:
  TypeId findOrCreateNamedType(NameId LocalName, NameId ModuleId) {
    for (size_t I = 0; I != M.Types.size(); ++I) {
      TypeId Id(static_cast<uint32_t>(I));
      const Type &Type = M.Types.get(Id);
      if (Type.Kind != TypeKind::Struct || NameId(Type.Data2) != LocalName)
        continue;
      NameId ExistingModule = M.Types.getStructModule(Id);
      if ((!ModuleId.isValid() && !ExistingModule.isValid()) ||
          ExistingModule == ModuleId)
        return Id;
    }
    TypeId Result = M.Types.addNamedStruct(LocalName);
    if (ModuleId.isValid())
      M.Types.setStructModule(Result, ModuleId);
    return Result;
  }

  llvm::Error parseNumber(uint64_t &Value) {
    size_t Start = Position;
    while (Position < Text.size() && llvm::isDigit(Text[Position]))
      ++Position;
    if (Start == Position)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "expected a number");
    if (Text.slice(Start, Position).getAsInteger(10, Value))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "invalid number");
    return llvm::Error::success();
  }

  llvm::StringRef readUntil(char Terminator) {
    size_t Start = Position;
    while (Position < Text.size() && Text[Position] != Terminator)
      ++Position;
    llvm::StringRef Result = Text.slice(Start, Position);
    if (Position < Text.size())
      ++Position;
    return Result;
  }

  llvm::Error parseFields(char Terminator,
                          llvm::SmallVectorImpl<TypeId> &Fields) {
    while (Position < Text.size() && Text[Position] != Terminator) {
      auto Field = parse();
      if (!Field)
        return Field.takeError();
      Fields.push_back(*Field);
      if (Position < Text.size() && Text[Position] == ',')
        ++Position;
      else
        break;
    }
    if (Position >= Text.size() || Text[Position] != Terminator)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "unterminated struct type");
    ++Position;
    return llvm::Error::success();
  }

  llvm::StringRef Text;
  Module &M;
  NamedTypeCache &NamedTypes;
  size_t Position = 0;
};

class ConstantReader {
public:
  ConstantReader(llvm::StringRef Text, Module &Module,
                 llvm::StringMap<FunctionId> &Functions,
                 llvm::StringMap<GlobalId> &Globals, NamedTypeCache &NamedTypes)
      : Text(Text), M(Module), Functions(Functions), Globals(Globals),
        NamedTypes(NamedTypes) {}

  llvm::Expected<ConstantId> parse(TypeId Expected) {
    if (Text.empty())
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "empty interface constant");
    char Kind = Text[0];
    llvm::StringRef Body = Text.drop_front();
    switch (Kind) {
    case 'i': {
      llvm::StringRef WidthText;
      llvm::StringRef ValueText;
      if (!split(Body, WidthText, ValueText))
        return error("malformed integer constant");
      uint64_t Width = 0;
      if (WidthText.getAsInteger(10, Width))
        return error("malformed integer width");
      llvm::APInt Value(static_cast<unsigned>(Width), ValueText, 16);
      return M.Constants.addInteger(Expected, Value);
    }
    case 'd': {
      llvm::StringRef WidthText;
      llvm::StringRef ValueText;
      if (!split(Body, WidthText, ValueText))
        return error("malformed floating constant");
      uint64_t Width = 0;
      if (WidthText.getAsInteger(10, Width))
        return error("malformed floating width");
      const Type &Type = M.Types.get(Expected);
      const llvm::fltSemantics *Semantics = &llvm::APFloat::IEEEsingle();
      switch (static_cast<FloatKind>(Type.Data0)) {
      case FloatKind::Half:
        Semantics = &llvm::APFloat::IEEEhalf();
        break;
      case FloatKind::BFloat:
        Semantics = &llvm::APFloat::BFloat();
        break;
      case FloatKind::Float:
        Semantics = &llvm::APFloat::IEEEsingle();
        break;
      case FloatKind::Double:
        Semantics = &llvm::APFloat::IEEEdouble();
        break;
      case FloatKind::X86_FP80:
        Semantics = &llvm::APFloat::x87DoubleExtended();
        break;
      case FloatKind::FP128:
        Semantics = &llvm::APFloat::IEEEquad();
        break;
      case FloatKind::PPC_FP128:
        Semantics = &llvm::APFloat::PPCDoubleDouble();
        break;
      }
      return M.Constants.addFloat(
          Expected,
          llvm::APFloat(*Semantics, llvm::APInt(static_cast<unsigned>(Width),
                                                ValueText, 16)));
    }
    case 'T':
      return M.Constants.addSimple(ConstantKind::TokenNone, Expected);
    case '0':
      return M.Constants.addSimple(ConstantKind::Null, Expected);
    case 'z':
      return M.Constants.addSimple(ConstantKind::Zero, Expected);
    case 'u':
      return M.Constants.addSimple(ConstantKind::Undef, Expected);
    case 'p':
      return M.Constants.addSimple(ConstantKind::Poison, Expected);
    case 'b': {
      llvm::StringRef Function;
      llvm::StringRef Block;
      llvm::StringRef Rest;
      if (!takeLength(Body, Function) || !takeLength(Body, Block))
        return error("malformed block address constant");
      (void)Rest;
      Constant BlockAddressConstant;
      BlockAddressConstant.Kind = ConstantKind::BlockAddress;
      BlockAddressConstant.Type = Expected;
      BlockAddressConstant.Data0 = M.Names.add(Function).getRawEncoding();
      BlockAddressConstant.Data1 = M.Names.add(Block).getRawEncoding();
      ConstantId Id = M.Constants.addExpr(Expected, 0, {});
      Constant &Stored = M.Constants.get(Id);
      Stored.Kind = ConstantKind::BlockAddress;
      Stored.Data0 = BlockAddressConstant.Data0;
      Stored.Data1 = BlockAddressConstant.Data1;
      return Id;
    }
    case 's': {
      std::string Bytes;
      if (!hexDecode(Body, Bytes))
        return error("malformed string constant");
      return M.Constants.addString(Expected, Bytes);
    }
    case 'S': {
      llvm::StringRef CountText;
      llvm::StringRef Values;
      if (!split(Body, CountText, Values))
        return error("malformed splat constant");
      uint64_t Count = 0;
      if (CountText.getAsInteger(10, Count))
        return error("malformed splat count");
      const Type &Type = M.Types.get(Expected);
      llvm::SmallVector<ConstantId, 0> Elements;
      for (uint64_t I = 0; I != Count; ++I) {
        llvm::StringRef ElementText;
        if (!takeLength(Values, ElementText))
          return error("truncated splat constant");
        ConstantReader Reader(ElementText, M, Functions, Globals, NamedTypes);
        auto Element = Reader.parse(TypeId(Type.Data0));
        if (!Element)
          return Element.takeError();
        Elements.push_back(*Element);
      }
      return M.Constants.addAggregate(ConstantKind::Splat, Expected, Elements);
    }
    case 'l':
    case 'a':
    case 't':
    case 'v': {
      llvm::StringRef CountText;
      llvm::StringRef Values;
      if (!split(Body, CountText, Values))
        return error("malformed aggregate constant");
      uint64_t Count = 0;
      if (CountText.getAsInteger(10, Count))
        return error("malformed aggregate count");
      const Type &Type = M.Types.get(Expected);
      llvm::SmallVector<TypeId, 0> ElementTypes;
      ConstantKind AggregateKind =
          Kind == 'l' ? ConstantKind::List
                      : (Kind == 'a' ? ConstantKind::Array
                                     : (Kind == 't' ? ConstantKind::Struct
                                                    : ConstantKind::Vector));
      if (Kind == 'l') {
        llvm::ArrayRef<TypeId> Parameters =
            M.Types.getTypeList(Type.Data1, Type.Data2);
        TypeId Element = Parameters.empty() ? M.VoidType : Parameters.front();
        for (uint64_t I = 0; I != Count; ++I)
          ElementTypes.push_back(Element);
      } else if (Kind == 'a' || Kind == 'v') {
        for (uint64_t I = 0; I != Count; ++I)
          ElementTypes.push_back(TypeId(Type.Data0));
      } else {
        for (TypeId Field : M.Types.getTypeList(Type.Data0, Type.Data1))
          ElementTypes.push_back(Field);
      }
      llvm::SmallVector<ConstantId, 0> Elements;
      for (uint64_t I = 0; I != Count; ++I) {
        llvm::StringRef ElementText;
        if (!takeLength(Values, ElementText))
          return error("truncated aggregate constant");
        ConstantReader Reader(ElementText, M, Functions, Globals, NamedTypes);
        TypeId ElementType;
        if (ElementTypes.empty())
          ElementType = Expected;
        else if (I < ElementTypes.size())
          ElementType = ElementTypes[I];
        else
          return error("too many aggregate elements");
        auto Element = Reader.parse(ElementType);
        if (!Element)
          return Element.takeError();
        Elements.push_back(*Element);
      }
      return M.Constants.addAggregate(AggregateKind, Expected, Elements);
    }
    case 'g':
    case 'n': {
      llvm::StringRef Name;
      if (!takeLength(Body, Name))
        return error("malformed symbol constant");
      if (Kind == 'g') {
        auto It = Globals.find(Name);
        if (It == Globals.end())
          return error("unknown global constant");
        return M.Constants.addGlobal(Expected, It->second);
      }
      auto It = Functions.find(Name);
      if (It == Functions.end())
        return error("unknown function constant");
      return M.Constants.addFunction(Expected, It->second);
    }
    case 'x': {
      llvm::StringRef OpcodeText;
      llvm::StringRef SourceText;
      llvm::StringRef PredicateText;
      llvm::StringRef CountText;
      llvm::StringRef HasRangeText;
      llvm::StringRef RangeStartText;
      llvm::StringRef RangeEndText;
      llvm::StringRef Values;
      if (!split(Body, OpcodeText, Values) ||
          !split(Values, SourceText, Values) ||
          !split(Values, PredicateText, Values) ||
          !split(Values, CountText, Values) ||
          !split(Values, HasRangeText, Values) ||
          !split(Values, RangeStartText, Values) ||
          !split(Values, RangeEndText, Values))
        return error("malformed expression constant");
      uint64_t Opcode = 0;
      uint64_t SourceType = 0;
      uint64_t Predicate = 0;
      uint64_t Count = 0;
      uint64_t HasRange = 0;
      uint64_t RangeStart = 0;
      uint64_t RangeEnd = 0;
      if (OpcodeText.getAsInteger(10, Opcode) ||
          SourceText.getAsInteger(10, SourceType) ||
          PredicateText.getAsInteger(10, Predicate) ||
          CountText.getAsInteger(10, Count) ||
          HasRangeText.getAsInteger(10, HasRange) ||
          RangeStartText.getAsInteger(10, RangeStart) ||
          RangeEndText.getAsInteger(10, RangeEnd))
        return error("malformed expression constant");
      llvm::SmallVector<ConstantId, 0> Operands;
      for (uint64_t I = 0; I != Count; ++I) {
        llvm::StringRef TypeEncoded;
        llvm::StringRef ConstantText;
        if (!takeLength(Values, TypeEncoded) ||
            !takeLength(Values, ConstantText))
          return error("truncated expression constant");
        TypeReader TypeReader(TypeEncoded, M, NamedTypes);
        auto Type = TypeReader.parse();
        if (!Type)
          return Type.takeError();
        ConstantReader Reader(ConstantText, M, Functions, Globals, NamedTypes);
        auto Operand = Reader.parse(*Type);
        if (!Operand)
          return Operand.takeError();
        Operands.push_back(*Operand);
      }
      ConstantId Result = M.Constants.addExpr(
          Expected, static_cast<unsigned>(Opcode), Operands);
      Constant &Stored = M.Constants.get(Result);
      Stored.Data3 = static_cast<uint32_t>(SourceType);
      Stored.Data4 = static_cast<uint32_t>(Predicate);
      Stored.HasRange = HasRange != 0;
      Stored.RangeStart = RangeStart;
      Stored.RangeEnd = RangeEnd;
      return Result;
    }
    default:
      return error("unknown interface constant");
    }
  }

private:
  llvm::Expected<ConstantId> error(llvm::StringRef Message) {
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   Message.str());
  }
  static bool split(llvm::StringRef Text, llvm::StringRef &First,
                    llvm::StringRef &Rest) {
    size_t Colon = Text.find(':');
    if (Colon == llvm::StringRef::npos)
      return false;
    First = Text.take_front(Colon);
    Rest = Text.drop_front(Colon + 1);
    return true;
  }
  static bool takeLength(llvm::StringRef &Text, llvm::StringRef &Value) {
    size_t Colon = Text.find(':');
    if (Colon == llvm::StringRef::npos)
      return false;
    uint64_t Length = 0;
    if (Text.take_front(Colon).getAsInteger(10, Length))
      return false;
    Text = Text.drop_front(Colon + 1);
    if (Length > Text.size())
      return false;
    Value = Text.take_front(Length);
    Text = Text.drop_front(Length);
    return true;
  }

  llvm::StringRef Text;
  Module &M;
  llvm::StringMap<FunctionId> &Functions;
  llvm::StringMap<GlobalId> &Globals;
  NamedTypeCache &NamedTypes;
};

} // namespace

llvm::Expected<std::unique_ptr<Module>> readInterface(llvm::StringRef Text) {
  auto NewModule = std::make_unique<Module>();
  NewModule->VoidType = NewModule->Types.addVoid();
  NewModule->LabelType = NewModule->Types.add(Type{TypeKind::Label});
  NewModule->TokenType = NewModule->Types.add(Type{TypeKind::Token});
  NewModule->MetadataType = NewModule->Types.add(Type{TypeKind::Metadata});
  llvm::SmallVector<llvm::StringRef, 0> Lines;
  Text.split(Lines, "\n");
  if (Lines.empty() ||
      !Lines[0].starts_with(
          ("pllvm-interface " + llvm::Twine(InterfaceVersion)).str()))
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "unsupported interface version");

  for (llvm::StringRef Line : Lines) {
    if (Line.starts_with("module "))
      NewModule->ModulePath = Line.drop_front(7).str();
    else if (Line.starts_with("package "))
      NewModule->PackageName = Line.drop_front(8).str();
    else if (Line.starts_with("pllvm-version "))
      NewModule->PllvmVersion = Line.drop_front(14).str();
    else if (Line.starts_with("llvm-version "))
      NewModule->LLVMVersion = Line.drop_front(13).str();
    else if (Line.starts_with("target "))
      NewModule->TargetTriple = Line.drop_front(7).str();
    else if (Line.starts_with("datalayout "))
      NewModule->DataLayout = Line.drop_front(11).str();
    else if (Line.starts_with("config "))
      NewModule->Configuration = Line.drop_front(7).str();
  }

  // Types first so recursive references and signatures resolve.
  llvm::StringMap<TypeId> ExportedTypesByName;
  NamedTypeCache NamedTypes;
  for (llvm::StringRef Line : Lines) {
    if (!Line.starts_with("type "))
      continue;
    Line = Line.drop_front(5);
    size_t Space = Line.find(' ');
    if (Space == llvm::StringRef::npos)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed interface type");
    llvm::StringRef Name = Line.take_front(Space);
    llvm::StringRef Body = Line.drop_front(Space + 1);
    TypeReader NamedReader(Body, *NewModule, NamedTypes);
    TypeId Named = NamedReader.getNamedType(Name, NewModule->ModulePath);
    NameId NameId = NewModule->Names.add(Name);
    NewModule->ExportedTypes.push_back({NameId, Named});
    ExportedTypesByName.try_emplace(NewModule->Names.get(NameId), Named);
    if (Body == "opaque") {
      NewModule->Types.setStructOpaque(Named, true);
      continue;
    }
    TypeReader BodyReader(Body, *NewModule, NamedTypes);
    auto BodyType = BodyReader.parse();
    if (!BodyType)
      return BodyType.takeError();
    const Type &Record = NewModule->Types.get(*BodyType);
    if (Record.Kind != TypeKind::Struct) {
      // A named alias to a non-struct type. Keep the placeholder's identity so
      // references already resolved through the name observe the aliased type,
      // and copy its record, including the structural fields of Data2.
      Type AliasRecord = Record;
      NewModule->Types.get(Named) = AliasRecord;
      continue;
    }
    llvm::SmallVector<TypeId, 0> Fields;
    for (TypeId Field :
         NewModule->Types.getTypeList(Record.Data0, Record.Data1))
      Fields.push_back(Field);
    NewModule->Types.setStructBody(
        Named, Fields, (Record.Flags & 1) != 0,
        NewModule->Types.getStructFieldNames(*BodyType));
  }

  for (llvm::StringRef Line : Lines) {
    if (!Line.starts_with("fields "))
      continue;
    Line = Line.drop_front(7);
    size_t Space = Line.find(' ');
    if (Space == llvm::StringRef::npos)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed interface fields");
    llvm::StringRef TypeName = Line.take_front(Space);
    llvm::StringRef Rest = Line.drop_front(Space + 1).trim();
    auto Found = ExportedTypesByName.find(TypeName);
    if (Found == ExportedTypesByName.end() || !Found->second.isValid())
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "interface fields reference an unknown "
                                     "type");
    TypeId Named = Found->second;
    llvm::SmallVector<NameId, 0> FieldNames;
    while (!Rest.empty()) {
      llvm::StringRef Word = Rest.split(' ').first;
      Rest = Rest.drop_front(Word.size()).trim();
      FieldNames.push_back(Word == "-" ? NameId() : NewModule->Names.add(Word));
    }
    const Type &Record = NewModule->Types.get(Named);
    if (Record.Kind != TypeKind::Struct || FieldNames.size() != Record.Data1)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "interface field count does not match "
                                     "the type body");
    NewModule->Types.setStructFieldNames(Named, FieldNames);
  }

  for (llvm::StringRef Line : Lines) {
    if (!Line.starts_with("meta "))
      continue;
    Line = Line.drop_front(5);
    size_t Space = Line.find(' ');
    if (Space == llvm::StringRef::npos)
      continue;
    llvm::StringRef Kind = Line.take_front(Space);
    llvm::StringRef Rest = Line.drop_front(Space + 1);
    size_t NameEnd = Rest.find(' ');
    llvm::StringRef Name =
        NameEnd == llvm::StringRef::npos ? Rest : Rest.take_front(NameEnd);
    llvm::StringRef EncodedText = NameEnd == llvm::StringRef::npos
                                      ? llvm::StringRef()
                                      : Rest.drop_front(NameEnd + 1);
    MetaItemKind MetaKind = MetaItemKind::MetaFunction;
    if (Kind == "template")
      MetaKind = MetaItemKind::Template;
    else if (Kind == "proc_macro")
      MetaKind = MetaItemKind::ProcMacro;
    else if (Kind == "macro")
      MetaKind = MetaItemKind::Macro;
    MetaItem Item;
    Item.Name = NewModule->Names.add(Name);
    Item.Kind = MetaKind;
    llvm::StringRef Encoded = EncodedText;
    size_t EncodedEnd = Encoded.find(' ');
    llvm::StringRef Options = EncodedEnd == llvm::StringRef::npos
                                  ? llvm::StringRef()
                                  : Encoded.drop_front(EncodedEnd + 1);
    if (EncodedEnd != llvm::StringRef::npos)
      Encoded = Encoded.take_front(EncodedEnd);
    if (!Encoded.empty() && !hexDecode(Encoded, Item.Text))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed meta text");
    llvm::SmallVector<llvm::StringRef, 4> Fields;
    Options.split(Fields, ' ', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    if (Fields.size() > 0) {
      uint64_t HasDefaults = 0;
      if (!Fields[0].getAsInteger(10, HasDefaults))
        Item.HasFastMathDefaults = HasDefaults != 0;
    }
    if (Fields.size() > 1) {
      uint64_t Flags = 0;
      if (!Fields[1].getAsInteger(10, Flags))
        Item.FastMathFlags = static_cast<uint16_t>(Flags);
    }
    if (Fields.size() > 2 && !hexDecode(Fields[2], Item.Origin))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed meta origin");
    if (Fields.size() > 3) {
      uint64_t Line = 0;
      if (!Fields[3].getAsInteger(10, Line))
        Item.OriginLine = static_cast<uint32_t>(Line);
    }
    NewModule->MetaItems.push_back(std::move(Item));
  }

  for (llvm::StringRef Line : Lines) {
    if (!Line.starts_with("inline "))
      continue;
    Line = Line.drop_front(7);
    size_t Space = Line.find(' ');
    if (Space == llvm::StringRef::npos)
      continue;
    llvm::StringRef Name = Line.take_front(Space);
    llvm::StringRef Encoded = Line.drop_front(Space + 1);
    Module::InlineFunction Inline;
    Inline.Name = NewModule->Names.add(Name);
    if (!Encoded.empty() && !hexDecode(Encoded, Inline.Text))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed inline function text");
    NewModule->InlineFunctions.push_back(std::move(Inline));
  }

  for (llvm::StringRef Line : Lines) {
    if (Line.starts_with("imports ")) {
      Line = Line.drop_front(8);
      if (!Line.empty())
        NewModule->ImportPaths.push_back(Line.str());
      continue;
    }
    if (Line.starts_with("cache-hash ")) {
      uint64_t Hash = 0;
      if (!Line.drop_front(11).getAsInteger(16, Hash))
        NewModule->CacheHash = Hash;
    }
  }

  llvm::StringMap<FunctionId> Functions;
  llvm::StringMap<GlobalId> Globals;
  for (llvm::StringRef Line : Lines) {
    bool Declaration = false;
    bool IsFunction = false;
    if (Line.starts_with("declare function ")) {
      Declaration = true;
      IsFunction = true;
      Line = Line.drop_front(17);
    } else if (Line.starts_with("declare global ")) {
      Declaration = true;
      Line = Line.drop_front(15);
    } else if (Line.starts_with("function ")) {
      IsFunction = true;
      Line = Line.drop_front(9);
    } else if (Line.starts_with("global ")) {
      Line = Line.drop_front(7);
    } else {
      continue;
    }
    size_t Space = Line.find(' ');
    if (Space == llvm::StringRef::npos)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed interface declaration");
    llvm::StringRef Name = Line.take_front(Space);
    llvm::StringRef TypeEncoded = Line.drop_front(Space + 1);
    TypeReader TypeReader(TypeEncoded, *NewModule, NamedTypes);
    auto Type = TypeReader.parse();
    if (!Type)
      return Type.takeError();
    if (IsFunction) {
      Function Function;
      Function.Name = NewModule->Names.add(Name);
      Function.Type = *Type;
      Function.IsDeclaration = Declaration;
      Function.IsExternal = Declaration;
      Functions[Name] =
          FunctionId(static_cast<uint32_t>(NewModule->Functions.size()));
      NewModule->Functions.push_back(Function);
    } else {
      Global Global;
      Global.Name = NewModule->Names.add(Name);
      Global.Type = *Type;
      Global.IsDeclaration = Declaration;
      Globals[Name] =
          GlobalId(static_cast<uint32_t>(NewModule->Globals.size()));
      NewModule->Globals.push_back(Global);
    }
  }

  // Constants may refer to declarations, so parse them after symbols.
  for (llvm::StringRef Line : Lines) {
    if (!Line.starts_with("constant "))
      continue;
    Line = Line.drop_front(9);
    size_t NameSpace = Line.find(' ');
    if (NameSpace == llvm::StringRef::npos)
      continue;
    llvm::StringRef Name = Line.take_front(NameSpace);
    Line = Line.drop_front(NameSpace + 1);
    size_t TypeSpace = Line.find(' ');
    if (TypeSpace == llvm::StringRef::npos)
      continue;
    llvm::StringRef TypeEncoded = Line.take_front(TypeSpace);
    llvm::StringRef ValueText = Line.drop_front(TypeSpace + 1);
    TypeReader TypeReader(TypeEncoded, *NewModule, NamedTypes);
    auto Type = TypeReader.parse();
    if (!Type)
      return Type.takeError();
    ConstantReader Reader(ValueText, *NewModule, Functions, Globals,
                          NamedTypes);
    auto Value = Reader.parse(*Type);
    if (!Value)
      return Value.takeError();
    NewModule->ExportedConstants.push_back(
        {NewModule->Names.add(Name), *Type, *Value});
  }

  for (llvm::StringRef Line : Lines) {
    if (!Line.starts_with("function-props "))
      continue;
    Line = Line.drop_front(15);
    llvm::SmallVector<llvm::StringRef, 13> Fields;
    Line.split(Fields, ' ', 13, true);
    if (Fields.size() < 13)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed function properties");
    auto Found = Functions.find(Fields[0]);
    if (Found == Functions.end())
      continue;
    Function &Function = NewModule->Functions[Found->second.getRawEncoding()];
    uint64_t Number = 0;
    Fields[1].getAsInteger(10, Number);
    Function.Link = static_cast<Linkage>(Number);
    Fields[2].getAsInteger(10, Number);
    Function.Vis = static_cast<Visibility>(Number);
    Fields[3].getAsInteger(10, Number);
    Function.DLLStorage = static_cast<DLLStorageClass>(Number);
    Fields[4].getAsInteger(10, Number);
    Function.CC = static_cast<CallingConv>(Number);
    Function.DsoLocal = Fields[5] != "0";
    Fields[6].getAsInteger(10, Number);
    Function.UnnamedAddr = static_cast<uint8_t>(Number);
    Fields[7].getAsInteger(10, Number);
    Function.AddressSpace = static_cast<uint32_t>(Number);
    auto DecodeName = [&](llvm::StringRef Field, semir::NameId &Name) {
      if (Field == "-")
        return;
      std::string Decoded;
      if (hexDecode(Field, Decoded))
        Name = NewModule->Names.add(Decoded);
    };
    DecodeName(Fields[8], Function.Partition);
    DecodeName(Fields[9], Function.Section);
    DecodeName(Fields[10], Function.Comdat);
    DecodeName(Fields[11], Function.GC);
    if (Fields[12] == "null")
      Function.PersonalityIsNull = true;
    else
      DecodeName(Fields[12], Function.Personality);
  }
  for (llvm::StringRef Line : Lines) {
    if (!Line.starts_with("global-props "))
      continue;
    Line = Line.drop_front(13);
    llvm::SmallVector<llvm::StringRef, 18> Fields;
    Line.split(Fields, ' ', 16, true);
    if (Fields.size() < 15)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed global properties");
    auto Found = Globals.find(Fields[0]);
    if (Found == Globals.end())
      continue;
    Global &Global = NewModule->Globals[Found->second.getRawEncoding()];
    uint64_t Number = 0;
    Fields[1].getAsInteger(10, Number);
    Global.Link = static_cast<Linkage>(Number);
    Fields[2].getAsInteger(10, Number);
    Global.Vis = static_cast<Visibility>(Number);
    Fields[3].getAsInteger(10, Number);
    Global.DLLStorage = static_cast<DLLStorageClass>(Number);
    Global.IsConstant = Fields[4] != "0";
    Global.IsThreadLocal = Fields[5] != "0";
    Fields[6].getAsInteger(10, Number);
    Global.TLS = static_cast<TLSModel>(Number);
    Global.DsoLocal = Fields[7] != "0";
    Fields[8].getAsInteger(10, Number);
    Global.UnnamedAddr = static_cast<uint8_t>(Number);
    Global.ExternallyInitialized = Fields[9] != "0";
    Fields[10].getAsInteger(10, Number);
    Global.Alignment = static_cast<uint32_t>(Number);
    Fields[11].getAsInteger(10, Number);
    Global.AddressSpace = static_cast<uint32_t>(Number);
    if (Fields[12] != "-") {
      std::string Decoded;
      if (hexDecode(Fields[12], Decoded))
        Global.Section = NewModule->Names.add(Decoded);
    }
    if (Fields[13] != "-") {
      std::string Decoded;
      if (hexDecode(Fields[13], Decoded))
        Global.Comdat = NewModule->Names.add(Decoded);
    }
    if (Fields[14] != "-") {
      std::string Decoded;
      if (hexDecode(Fields[14], Decoded))
        Global.Partition = NewModule->Names.add(Decoded);
    }
    if (Fields.size() >= 16) {
      Fields[15].getAsInteger(10, Number);
      Global.SanitizerMetadata = static_cast<uint8_t>(Number);
    }
    if (Fields.size() >= 17 && Fields[16] != "-") {
      int64_t CodeModel = -1;
      if (!Fields[16].getAsInteger(10, CodeModel) && CodeModel >= 0 &&
          CodeModel <= 4)
        Global.CodeModel = static_cast<int8_t>(CodeModel);
    }
  }
  for (llvm::StringRef Line : Lines) {
    if (!Line.starts_with("comdat "))
      continue;
    Line = Line.drop_front(7);
    llvm::SmallVector<llvm::StringRef, 3> Fields;
    Line.split(Fields, ' ', 2, true);
    if (Fields.size() < 2)
      continue;
    Comdat Comdat;
    Comdat.Name = NewModule->Names.add(Fields[0]);
    Comdat.Kind = NewModule->Names.add(Fields[1]);
    NewModule->Comdats.push_back(Comdat);
  }
  for (llvm::StringRef Line : Lines) {
    if (!Line.starts_with("alias "))
      continue;
    Line = Line.drop_front(6);
    llvm::SmallVector<llvm::StringRef, 12> Fields;
    Line.split(Fields, ' ', 11, true);
    if (Fields.size() < 12)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed alias record");
    TypeReader TypeReader(Fields[1], *NewModule, NamedTypes);
    auto Type = TypeReader.parse();
    if (!Type)
      return Type.takeError();
    Alias Alias;
    Alias.Name = NewModule->Names.add(Fields[0]);
    Alias.Type = *Type;
    ConstantId Aliasee;
    auto Function = Functions.find(Fields[2]);
    if (Function != Functions.end()) {
      Aliasee = NewModule->Constants.addFunction(*Type, Function->second);
    } else {
      auto Global = Globals.find(Fields[2]);
      if (Global == Globals.end())
        continue;
      Aliasee = NewModule->Constants.addGlobal(*Type, Global->second);
    }
    Alias.Aliasee = NewModule->Values.add(ValueKind::Constant, *Type,
                                          Aliasee.getRawEncoding());
    uint64_t Number = 0;
    Fields[3].getAsInteger(10, Number);
    Alias.Link = static_cast<Linkage>(Number);
    Fields[4].getAsInteger(10, Number);
    Alias.Vis = static_cast<Visibility>(Number);
    Alias.IsIFunc = Fields[5] != "0";
    Alias.DsoLocal = Fields[6] != "0";
    Fields[7].getAsInteger(10, Number);
    Alias.UnnamedAddr = static_cast<uint8_t>(Number);
    Fields[8].getAsInteger(10, Number);
    Alias.DLLStorage = static_cast<DLLStorageClass>(Number);
    Alias.IsThreadLocal = Fields[9] != "0";
    Fields[10].getAsInteger(10, Number);
    Alias.TLS = static_cast<TLSModel>(Number);
    if (Fields[11] != "-") {
      std::string Decoded;
      if (hexDecode(Fields[11], Decoded))
        Alias.Partition = NewModule->Names.add(Decoded);
    }
    NewModule->Aliases.push_back(Alias);
  }

  // Attributes last so their owners exist.
  for (llvm::StringRef Line : Lines) {
    if (!Line.starts_with("attr "))
      continue;
    llvm::SmallVector<llvm::StringRef, 8> Fields;
    Line.split(Fields, ' ', 7, true);
    if (Fields.size() < 7)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed interface attribute");
    llvm::StringRef OwnerKind = Fields[1];
    llvm::StringRef OwnerName = Fields[2];
    llvm::StringRef Slot = Fields[3];
    llvm::StringRef Kind = Fields[4];
    llvm::StringRef Name = Fields[5];
    uint64_t ValueLength = 0;
    if (Fields[6].getAsInteger(10, ValueLength))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "malformed attribute length");
    llvm::StringRef Value = Fields.size() > 7 ? Fields[7] : llvm::StringRef();
    if (Value.size() > ValueLength)
      Value = Value.take_front(ValueLength);
    Attribute Attribute;
    if (Kind == "e") {
      Attribute.Kind = AttributeKind::Enum;
      Attribute.Name = NewModule->Names.add(Name);
    } else if (Kind == "i") {
      Attribute.Kind = AttributeKind::Integer;
      Attribute.Name = NewModule->Names.add(Name);
      if (Value.getAsInteger(10, Attribute.Value))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed integer attribute");
    } else if (Kind == "t") {
      Attribute.Kind = AttributeKind::Type;
      Attribute.Name = NewModule->Names.add(Name);
      TypeReader TypeReader(Value, *NewModule, NamedTypes);
      auto Type = TypeReader.parse();
      if (!Type)
        return Type.takeError();
      Attribute.Type = *Type;
    } else if (Kind == "s") {
      std::string Decoded;
      if (!hexDecode(Value, Decoded))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed string attribute");
      Attribute.Kind = AttributeKind::String;
      Attribute.Name = NewModule->Names.add(Decoded);
    } else if (Kind == "m" || Kind == "c" || Kind == "n" || Kind == "A" ||
               Kind == "S" || Kind == "D" || Kind == "O") {
      uint64_t Number = 0;
      if (Value.getAsInteger(10, Number))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed attribute payload");
      Attribute.Name = NewModule->Names.add(Name);
      if (Kind == "m") {
        Attribute.Kind = AttributeKind::Memory;
        Attribute.Data0 = static_cast<uint32_t>(Number);
      } else if (Kind == "c") {
        Attribute.Kind = AttributeKind::Captures;
        Attribute.Data0 = static_cast<uint32_t>(Number);
      } else if (Kind == "n") {
        Attribute.Kind = AttributeKind::NoFPClass;
        Attribute.Data0 = static_cast<uint32_t>(Number);
      } else {
        Attribute.Value = Number;
        Attribute.Kind = Kind == "A"   ? AttributeKind::Alignment
                         : Kind == "S" ? AttributeKind::StackAlignment
                         : Kind == "D" ? AttributeKind::Dereferenceable
                                       : AttributeKind::DereferenceableOrNull;
      }
    } else if (Kind == "a" || Kind == "v") {
      llvm::SmallVector<llvm::StringRef, 2> Parts;
      Value.split(Parts, ';');
      uint64_t First = 0;
      if (Parts[0].getAsInteger(10, First))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed attribute argument");
      Attribute.Name = NewModule->Names.add(Name);
      Attribute.Value = First;
      Attribute.Kind =
          Kind == "a" ? AttributeKind::AllocSize : AttributeKind::VScaleRange;
      if (Parts.size() > 1) {
        uint64_t Second = 0;
        if (Parts[1].getAsInteger(10, Second))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed attribute argument");
        Attribute.Values.push_back(Second);
      }
    } else if (Kind == "r") {
      llvm::StringRef TypePart = Value;
      llvm::StringRef TextPart;
      size_t Semicolon = Value.find(';');
      if (Semicolon != llvm::StringRef::npos) {
        TypePart = Value.take_front(Semicolon);
        TextPart = Value.drop_front(Semicolon + 1);
      }
      Attribute.Kind = AttributeKind::Range;
      Attribute.Name = NewModule->Names.add(Name);
      TypeReader TypeReader(TypePart, *NewModule, NamedTypes);
      auto Type = TypeReader.parse();
      if (!Type)
        return Type.takeError();
      Attribute.Type = *Type;
      Attribute.Text = NewModule->Names.add(TextPart);
    } else if (Kind == "k") {
      std::string Decoded;
      if (!hexDecode(Value, Decoded))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed string attribute");
      Attribute.Kind = AttributeKind::AllocKind;
      Attribute.Name = NewModule->Names.add(Name);
      Attribute.Text = NewModule->Names.add(Decoded);
    } else if (Kind == "E") {
      Attribute.Name = NewModule->Names.add(Name);
      Attribute.Kind = AttributeKind::ElementType;
      TypeReader TypeReader(Value, *NewModule, NamedTypes);
      auto Type = TypeReader.parse();
      if (!Type)
        return Type.takeError();
      Attribute.Type = *Type;
    } else if (Kind == "N" || Kind == "F") {
      std::string Decoded;
      if (!hexDecode(Value, Decoded))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed attribute text");
      Attribute.Name = NewModule->Names.add(Name);
      Attribute.Kind = Kind == "N" ? AttributeKind::Initializes
                                   : AttributeKind::DenormalFPEnv;
      Attribute.Text = NewModule->Names.add(Decoded);
    } else if (Kind == "U") {
      Attribute.Name = NewModule->Names.add(Name);
      Attribute.Kind = AttributeKind::UWTable;
      if (Value.getAsInteger(10, Attribute.Value))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed uwtable attribute");
    } else if (Kind == "J") {
      Attribute.Name = NewModule->Names.add(Name);
      Attribute.Kind = AttributeKind::DeadOnReturn;
      llvm::StringRef PresentText;
      llvm::StringRef BytesText;
      std::tie(PresentText, BytesText) = Value.split(';');
      uint64_t Present = 0;
      uint64_t Bytes = 0;
      if (PresentText.getAsInteger(10, Present) ||
          BytesText.getAsInteger(10, Bytes))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed dead_on_return attribute");
      Attribute.Value = Bytes;
      if (Present != 0)
        Attribute.Values.push_back(1);
    } else if (Kind == "B" || Kind == "b" || Kind == "R" || Kind == "P" ||
               Kind == "I") {
      Attribute.Name = NewModule->Names.add(Name);
      Attribute.Kind = Kind == "B"   ? AttributeKind::ByVal
                       : Kind == "b" ? AttributeKind::ByRef
                       : Kind == "R" ? AttributeKind::StructRet
                       : Kind == "P" ? AttributeKind::Preallocated
                                     : AttributeKind::InAlloca;
      TypeReader TypeReader(Value, *NewModule, NamedTypes);
      auto Type = TypeReader.parse();
      if (!Type)
        return Type.takeError();
      Attribute.Type = *Type;
    } else {
      continue;
    }
    AttributeId AttributeId = NewModule->Attributes.add(Attribute);
    if (OwnerKind == "function") {
      auto It = Functions.find(OwnerName);
      if (It == Functions.end())
        continue;
      Function &Function = NewModule->Functions[It->second.getRawEncoding()];
      if (Slot == "return")
        Function.ReturnAttributes.push_back(AttributeId);
      else if (Slot == "function")
        Function.Attributes.push_back(AttributeId);
      else if (Slot.starts_with("param")) {
        uint64_t Index = 0;
        if (Slot.drop_front(5).getAsInteger(10, Index))
          continue;
        if (Function.ParamAttributes.size() <= Index)
          Function.ParamAttributes.resize(Index + 1);
        Function.ParamAttributes[Index].push_back(AttributeId);
      }
    } else if (OwnerKind == "global" && Slot == "global") {
      auto It = Globals.find(OwnerName);
      if (It == Globals.end())
        continue;
      NewModule->Globals[It->second.getRawEncoding()].Attributes.push_back(
          AttributeId);
    }
  }

  return std::unique_ptr<Module>(std::move(NewModule));
}

} // namespace pllvm::semir
