// SPDX-License-Identifier: Apache-2.0
#include "pllvm/CodeGen/ExportHeader.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/Path.h"

#include <string>

namespace pllvm {

namespace {

struct CTypeState {
  std::string Declarations;
  llvm::DenseMap<uint32_t, std::string> Generated;
  /// First type that cannot be spelled in C, if any.  The header is only
  /// written when every exported type could be translated.
  std::string Unsupported;
  unsigned Counter = 0;
};

} // namespace

static std::string getCType(const semir::Module &Module, semir::TypeId Id,
                            CTypeState &State);

static std::string unsupportedType(CTypeState &State, llvm::StringRef Message) {
  if (State.Unsupported.empty())
    State.Unsupported = Message.str();
  return "void";
}

static std::string getStructName(const semir::Module &Module,
                                 const semir::Type &Type, CTypeState &State) {
  if (semir::NameId(static_cast<uint32_t>(Type.Data2)).isValid()) {
    llvm::StringRef Name =
        Module.Names.get(semir::NameId(static_cast<uint32_t>(Type.Data2)));
    auto CName = Module.CTypeNames.find(Name);
    if (CName != Module.CTypeNames.end())
      return CName->second;
    if (!Name.empty())
      return Name.str();
  }
  return "__pllvm_struct_" + std::to_string(State.Counter++);
}

static std::string getStructDefinition(const semir::Module &Module,
                                       semir::TypeId Id, CTypeState &State,
                                       llvm::StringRef Name) {
  auto Generated = State.Generated.find(Id.getRawEncoding());
  if (Generated != State.Generated.end())
    return Generated->second;
  State.Generated[Id.getRawEncoding()] = Name.str();
  llvm::ArrayRef<semir::TypeId> Fields = Module.Types.getTypeList(
      Module.Types.get(Id).Data0, Module.Types.get(Id).Data1);
  std::string FieldsText;
  FieldsText.reserve(Fields.size() * 16);
  for (size_t I = 0; I != Fields.size(); ++I) {
    if (I)
      FieldsText += " ";
    FieldsText += getCType(Module, Fields[I], State);
    FieldsText += " f" + std::to_string(I) + ";";
  }
  bool Packed = (Module.Types.get(Id).Flags & 1) != 0;
  if (Packed)
    State.Declarations += "#pragma pack(push, 1)\n";
  State.Declarations += "typedef struct";
  if (!Name.starts_with("__pllvm_struct_")) {
    State.Declarations += ' ';
    State.Declarations += Name;
  }
  State.Declarations += " { ";
  State.Declarations += FieldsText;
  State.Declarations += " } ";
  State.Declarations += Name;
  State.Declarations += ";\n";
  if (Packed)
    State.Declarations += "#pragma pack(pop)\n";
  return Name.str();
}

static std::string getCType(const semir::Module &Module, semir::TypeId Id,
                            CTypeState &State) {
  const semir::Type &Type = Module.Types.get(Id);
  // Aggregate spellings go through the CTypeNames lookups and generated-name
  // counters below; a type that was already spelled can be returned directly.
  bool Cacheable = Type.Kind == semir::TypeKind::Array ||
                   Type.Kind == semir::TypeKind::Struct;
  if (Cacheable) {
    auto Generated = State.Generated.find(Id.getRawEncoding());
    if (Generated != State.Generated.end())
      return Generated->second;
  }
  if (auto Named = Module.CTypeNamesByType.find(Id.getRawEncoding());
      Named != Module.CTypeNamesByType.end()) {
    if (Cacheable)
      State.Generated[Id.getRawEncoding()] = Named->second;
    return Named->second;
  }
  if (Type.Kind == semir::TypeKind::Struct &&
      semir::NameId(static_cast<uint32_t>(Type.Data2)).isValid()) {
    llvm::StringRef LlvmName =
        Module.Names.get(semir::NameId(static_cast<uint32_t>(Type.Data2)));
    auto CName = Module.CTypeNames.find(LlvmName);
    if (CName != Module.CTypeNames.end()) {
      State.Generated[Id.getRawEncoding()] = CName->second;
      return CName->second;
    }
  }
  switch (Type.Kind) {
  case semir::TypeKind::Void:
    return "void";
  case semir::TypeKind::Integer:
    if (Type.Data0 == 1)
      return "_Bool";
    if (Type.Data0 == 8)
      return "int8_t";
    if (Type.Data0 == 16)
      return "int16_t";
    if (Type.Data0 == 32)
      return "int32_t";
    if (Type.Data0 == 64)
      return "int64_t";
    return "__int128";
  case semir::TypeKind::Float:
    switch (static_cast<semir::FloatKind>(Type.Data0)) {
    case semir::FloatKind::Float:
      return "float";
    case semir::FloatKind::Double:
      return "double";
    case semir::FloatKind::X86_FP80:
      return "long double";
    case semir::FloatKind::Half:
    case semir::FloatKind::BFloat:
    case semir::FloatKind::FP128:
    case semir::FloatKind::PPC_FP128:
      return unsupportedType(State,
                             "C export does not support this floating-point "
                             "type");
    }
    llvm_unreachable("unknown float kind");
  case semir::TypeKind::Pointer:
    return "void *";
  case semir::TypeKind::Array: {
    std::string Name = "__pllvm_array_" + std::to_string(State.Counter++);
    State.Generated[Id.getRawEncoding()] = Name;
    std::string Element = getCType(Module, semir::TypeId(Type.Data0), State);
    State.Declarations += "typedef " + Element + " " + Name + "[" +
                          std::to_string(Type.Data1) + "];\n";
    return Name;
  }
  case semir::TypeKind::Struct: {
    std::string Name = getStructName(Module, Type, State);
    return getStructDefinition(Module, Id, State, Name);
  }
  default:
    return "void *";
  }
}

static bool isCIdentifier(llvm::StringRef Name) {
  if (Name.empty())
    return false;
  auto Starts = [](char C) {
    return (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z') || C == '_';
  };
  if (!Starts(Name.front()))
    return false;
  for (char C : Name.drop_front())
    if (!Starts(C) && !(C >= '0' && C <= '9'))
      return false;
  return true;
}

/// C keywords cannot appear as parameter names. This mirrors the name check
/// used for exported symbols and annotation names.
static bool isCKeyword(llvm::StringRef Name) {
  static constexpr llvm::StringLiteral Keywords[] = {
      "auto",       "break",     "case",           "char",
      "const",      "continue",  "default",        "do",
      "double",     "else",      "enum",           "extern",
      "float",      "for",       "goto",           "if",
      "inline",     "int",       "long",           "register",
      "restrict",   "return",    "short",          "signed",
      "sizeof",     "static",    "struct",         "switch",
      "typedef",    "union",     "unsigned",       "void",
      "volatile",   "while",     "_Alignas",       "_Alignof",
      "_Atomic",    "_Bool",     "_Complex",       "_Generic",
      "_Imaginary", "_Noreturn", "_Static_assert", "_Thread_local",
      "alignas",    "alignof",   "bool",           "constexpr",
      "false",      "nullptr",   "static_assert",  "thread_local",
      "true",       "typeof",    "typeof_unqual"};
  return llvm::is_contained(Keywords, Name);
}

static bool isUsableParameterName(llvm::StringRef Name) {
  return isCIdentifier(Name) && !isCKeyword(Name);
}

llvm::Error writeCHeader(const semir::Module &Module, llvm::raw_ostream &Os,
                         llvm::StringRef HeaderName) {
  std::string Guard = llvm::sys::path::stem(HeaderName).str();
  for (char &C : Guard) {
    if (C >= 'a' && C <= 'z')
      C = static_cast<char>(C - 'a' + 'A');
    else if (!((C >= 'A' && C <= 'Z') || (C >= '0' && C <= '9')))
      C = '_';
  }
  Guard += "_H";
  CTypeState State;
  std::string Declarations;
  Declarations.reserve(Module.Functions.size() * 8 + Module.Globals.size() * 8);
  for (const semir::Function &Function : Module.Functions) {
    if (!Function.HasCExport)
      continue;
    const semir::Type &FunctionType = Module.Types.get(Function.Type);
    semir::TypeId ReturnType(FunctionType.Data0);
    llvm::ArrayRef<semir::TypeId> Params =
        Module.Types.getTypeList(FunctionType.Data1, FunctionType.Data2);
    llvm::StringRef ExportName = Function.CExportName.isValid()
                                     ? Module.Names.get(Function.CExportName)
                                     : Module.Names.get(Function.Name);
    if ((FunctionType.Flags & 1) != 0 && Params.empty())
      return llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "C export does not support variadic function '%s' without a named "
          "parameter",
          ExportName.str().c_str());
    Declarations += getCType(Module, ReturnType, State);
    Declarations += ' ';
    Declarations += ExportName;
    Declarations += '(';
    for (size_t I = 0; I != Params.size(); ++I) {
      if (I)
        Declarations += ", ";
      Declarations += getCType(Module, Params[I], State);
      Declarations += ' ';
      llvm::StringRef ParamName = I < Function.ParamNames.size()
                                      ? Module.Names.get(Function.ParamNames[I])
                                      : llvm::StringRef();
      std::string FallbackName;
      if (!isUsableParameterName(ParamName)) {
        FallbackName = "arg" + std::to_string(I);
        ParamName = FallbackName;
      }
      Declarations += ParamName;
    }
    if ((FunctionType.Flags & 1) != 0)
      Declarations += ", ...";
    Declarations += ");\n";
  }
  for (const semir::Global &Global : Module.Globals) {
    if (!Global.HasCExport)
      continue;
    llvm::StringRef Name = Global.CExportName.isValid()
                               ? Module.Names.get(Global.CExportName)
                               : Module.Names.get(Global.Name);
    Declarations += "extern ";
    Declarations += getCType(Module, Global.Type, State);
    Declarations += ' ';
    Declarations += Name;
    Declarations += ";\n";
  }
  if (!State.Unsupported.empty())
    return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                   State.Unsupported.c_str());

  Os << "/* Generated by pllvm. Do not edit. */\n";
  Os << "#ifndef " << Guard << "\n#define " << Guard << "\n\n";
  Os << "#include <stdint.h>\n";
  llvm::StringSet<> EmittedIncludes;
  EmittedIncludes.insert("<stdint.h>");
  for (semir::NameId Include : Module.CIncludes) {
    llvm::StringRef Value = Module.Names.get(Include);
    if (EmittedIncludes.insert(Value).second)
      Os << "#include " << Value << "\n";
  }
  Os << "\n";
  for (const std::string &Declaration : Module.CDeclarations)
    Os << Declaration << "\n";
  if (!Module.CDeclarations.empty())
    Os << "\n";
  Os << State.Declarations;
  if (!State.Declarations.empty())
    Os << "\n";
  Os << "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n";
  Os << Declarations;
  Os << "\n#ifdef __cplusplus\n}\n#endif\n\n#endif\n";
  return llvm::Error::success();
}

} // namespace pllvm
