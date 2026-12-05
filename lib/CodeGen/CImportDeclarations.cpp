// SPDX-License-Identifier: Apache-2.0
#include "CImportInternal.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Lex/Lexer.h"
#include "clang/Lex/MacroInfo.h"
#include "clang/Lex/PreprocessingRecord.h"
#include "clang/Lex/Preprocessor.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/MathExtras.h"

#include <limits>
#include <optional>
#include <string>

namespace pllvm::codegen {

static std::string decodeCStringLiteral(llvm::StringRef Text) {
  if (Text.size() >= 2 && ((Text.front() == '"' && Text.back() == '"') ||
                           (Text.front() == '\'' && Text.back() == '\'')))
    Text = Text.slice(1, Text.size() - 1);
  std::string Result;
  Result.reserve(Text.size());
  for (size_t I = 0; I < Text.size(); ++I) {
    char C = Text[I];
    if (C != '\\' || I + 1 >= Text.size()) {
      Result.push_back(C);
      continue;
    }
    char Escape = Text[++I];
    switch (Escape) {
    case 'n':
      Result.push_back('\n');
      break;
    case 'r':
      Result.push_back('\r');
      break;
    case 't':
      Result.push_back('\t');
      break;
    case '0':
      Result.push_back('\0');
      break;
    case '\\':
    case '"':
    case '\'':
      Result.push_back(Escape);
      break;
    case 'x': {
      unsigned Value = 0;
      size_t Digits = 0;
      while (I + 1 < Text.size() && Digits != 2 &&
             llvm::isHexDigit(Text[I + 1])) {
        int Digit = llvm::hexDigitValue(Text[++I]);
        Value = Value * 16 + static_cast<unsigned>(Digit);
        ++Digits;
      }
      Result.push_back(static_cast<char>(Value));
      break;
    }
    default:
      Result.push_back(Escape);
      break;
    }
  }
  return Result;
}

namespace {

class MacroExpressionParser {
public:
  MacroExpressionParser(llvm::ArrayRef<std::string> Spellings,
                        const llvm::StringMap<int64_t> &Integers)
      : Spellings(Spellings), Integers(Integers) {}

  /// Returns the value when the whole expression is well formed and every
  /// token is consumed.
  std::optional<int64_t> parse() {
    std::optional<int64_t> Value = parseBinary(0);
    if (!Value || Position != Spellings.size())
      return std::nullopt;
    return Value;
  }

private:
  std::optional<int64_t> parsePrimary() {
    if (Position >= Spellings.size())
      return std::nullopt;
    const std::string &Text = Spellings[Position];
    if (Text == "(") {
      ++Position;
      auto Value = parseBinary(0);
      if (!Value || Position >= Spellings.size() || Spellings[Position] != ")")
        return std::nullopt;
      ++Position;
      return Value;
    }
    if (llvm::StringRef(Text).starts_with("'") &&
        llvm::StringRef(Text).ends_with("'")) {
      ++Position;
      std::string Decoded = decodeCStringLiteral(Text);
      if (Decoded.empty())
        return std::nullopt;
      return static_cast<int64_t>(static_cast<unsigned char>(Decoded.front()));
    }
    bool IdentifierStart = llvm::isAlpha(Text[0]) || Text[0] == '_';
    if (IdentifierStart) {
      auto It = Integers.find(Text);
      if (It == Integers.end())
        return std::nullopt;
      ++Position;
      return It->second;
    }
    llvm::StringRef Number = Text;
    while (!Number.empty() && (Number.back() == 'u' || Number.back() == 'U' ||
                               Number.back() == 'l' || Number.back() == 'L'))
      Number = Number.drop_back();
    uint64_t Value = 0;
    if (Number.empty() || Number.getAsInteger(0, Value))
      return std::nullopt;
    ++Position;
    return static_cast<int64_t>(Value);
  }

  std::optional<int64_t> parseUnary() {
    if (Position < Spellings.size()) {
      const std::string &Text = Spellings[Position];
      if (Text == "-" || Text == "+" || Text == "~" || Text == "!") {
        ++Position;
        auto Value = parseUnary();
        if (!Value)
          return std::nullopt;
        if (Text == "-") {
          // Negating the most negative value is undefined; such a macro has no
          // value the importer can represent.
          if (*Value == std::numeric_limits<int64_t>::min())
            return std::nullopt;
          return -*Value;
        }
        if (Text == "+")
          return *Value;
        if (Text == "~")
          return ~*Value;
        return *Value == 0 ? 1 : 0;
      }
    }
    return parsePrimary();
  }

  std::optional<int64_t> parseBinary(int MinPrecedence) {
    auto Lhs = parseUnary();
    if (!Lhs)
      return std::nullopt;
    while (Position < Spellings.size()) {
      const std::string &Op = Spellings[Position];
      int Precedence = 0;
      if (Op == "*" || Op == "/" || Op == "%")
        Precedence = 5;
      else if (Op == "+" || Op == "-")
        Precedence = 4;
      else if (Op == "<<" || Op == ">>")
        Precedence = 3;
      else if (Op == "&")
        Precedence = 2;
      else if (Op == "^")
        Precedence = 1;
      else if (Op == "|")
        Precedence = 0;
      else
        break;
      if (Precedence < MinPrecedence)
        break;
      ++Position;
      auto Rhs = parseBinary(Precedence + 1);
      if (!Rhs)
        return std::nullopt;
      int64_t Result = 0;
      if (Op == "*") {
        if (llvm::MulOverflow(*Lhs, *Rhs, Result))
          return std::nullopt;
        *Lhs = Result;
      } else if (Op == "/") {
        if (*Rhs == 0 ||
            (*Lhs == std::numeric_limits<int64_t>::min() && *Rhs == -1))
          return std::nullopt;
        *Lhs /= *Rhs;
      } else if (Op == "%") {
        if (*Rhs == 0 ||
            (*Lhs == std::numeric_limits<int64_t>::min() && *Rhs == -1))
          return std::nullopt;
        *Lhs %= *Rhs;
      } else if (Op == "+") {
        if (llvm::AddOverflow(*Lhs, *Rhs, Result))
          return std::nullopt;
        *Lhs = Result;
      } else if (Op == "-") {
        if (llvm::SubOverflow(*Lhs, *Rhs, Result))
          return std::nullopt;
        *Lhs = Result;
      } else if (Op == "<<") {
        if (*Rhs < 0 || *Rhs >= 64)
          return std::nullopt;
        *Lhs = static_cast<int64_t>(static_cast<uint64_t>(*Lhs) << *Rhs);
      } else if (Op == ">>") {
        if (*Rhs < 0 || *Rhs >= 64)
          return std::nullopt;
        *Lhs >>= *Rhs;
      } else if (Op == "&")
        *Lhs &= *Rhs;
      else if (Op == "^")
        *Lhs ^= *Rhs;
      else if (Op == "|")
        *Lhs |= *Rhs;
    }
    return Lhs;
  }

  llvm::ArrayRef<std::string> Spellings;
  const llvm::StringMap<int64_t> &Integers;
  size_t Position = 0;
};

} // namespace

void CImporter::Impl::importCRecord(clang::RecordDecl *Decl,
                                    llvm::StringRef NameSpace) {
  if (Decl->getName().empty())
    return;
  CRecordNamespace.assign(NameSpace.begin(), NameSpace.end());
  semir::TypeId Type = getRecordType(Decl);
  if (Decl->isCompleteDefinition())
    fillRecordType(Decl, Type);
  else
    Module.Types.setStructOpaque(Type, true);
}

void CImporter::Impl::importCEnum(clang::EnumDecl *Decl,
                                  llvm::StringRef NameSpace) {
  CRecordNamespace.assign(NameSpace.begin(), NameSpace.end());
  semir::TypeId Type = getEnumType(Decl);
  unsigned Bits = Module.Types.get(Type).Kind == semir::TypeKind::Integer
                      ? Module.Types.get(Type).Data0
                      : 32;
  llvm::SmallString<64> Qualified;
  for (clang::EnumConstantDecl *Constant : Decl->enumerators()) {
    llvm::StringRef Name = Constant->getName();
    if (Name.empty())
      continue;
    llvm::APInt Value = Constant->getInitVal();
    semir::ConstantId Id =
        Module.Constants.addInteger(Type, Value.sextOrTrunc(Bits));
    setQualifiedName(Qualified, NameSpace, Name, /*AlwaysSeparate=*/true);
    Hooks.addConstant(Qualified, Type, Id);
  }
}

void CImporter::Impl::importCTypedef(clang::TypedefNameDecl *Decl,
                                     llvm::StringRef NameSpace) {
  llvm::StringRef Name = Decl->getName();
  if (Name.empty())
    return;
  CRecordNamespace.assign(NameSpace.begin(), NameSpace.end());
  UnsupportedCType = false;
  semir::TypeId Type = convertCType(Decl->getUnderlyingType());
  // A typedef for a type pllvm cannot represent has no usable named type;
  // leave it out so uses of the name are reported as undeclared.
  if (UnsupportedCType)
    return;
  llvm::SmallString<64> Qualified;
  setQualifiedName(Qualified, NameSpace, Name, /*AlwaysSeparate=*/true);
  Hooks.addNamedType(Qualified, Type);
}

void CImporter::Impl::importCVar(clang::VarDecl *Decl,
                                 llvm::StringRef NameSpace) {
  if (!Decl->hasGlobalStorage())
    return;
  if (Decl->getFormalLinkage() == clang::Linkage::Internal ||
      Decl->getFormalLinkage() == clang::Linkage::None)
    return;
  llvm::StringRef Name = Decl->getName();
  if (Name.empty())
    return;
  llvm::SmallString<64> Qualified;
  setQualifiedName(Qualified, NameSpace, Name, /*AlwaysSeparate=*/false);
  if (Hooks.hasGlobal(Qualified))
    return;
  CRecordNamespace.assign(NameSpace.begin(), NameSpace.end());
  semir::Global Global;
  Global.Name = Module.Names.add(Name);
  UnsupportedCType = false;
  Global.Type = convertCType(Decl->getType());
  // Skip a global whose type has no pllvm representation rather than exposing
  // the placeholder type.
  if (UnsupportedCType)
    return;
  if (auto Existing = ImportedCGlobals.find(Name);
      Existing != ImportedCGlobals.end()) {
    const semir::Global &First =
        Module.Globals[Existing->second.getRawEncoding()];
    bool SameConstant = First.IsConstant == Decl->getType().isConstQualified();
    if (!SameConstant || !structurallyEqual(First.Type, Global.Type)) {
      Diagnostics.report(
          DiagnosticID::err_c_abi, SourceLocation(),
          {"C symbol '" + Name.str() +
           "' is declared with incompatible types in different importC "
           "namespaces"});
      return;
    }
    Hooks.addGlobal(Qualified, Existing->second);
    return;
  }
  Global.Link = semir::Linkage::External;
  Global.IsDeclaration = true;
  Global.IsConstant = Decl->getType().isConstQualified();
  semir::GlobalId Id(static_cast<uint32_t>(Module.Globals.size()));
  Module.Globals.push_back(std::move(Global));
  ImportedCGlobals[Name] = Id;
  Hooks.addGlobal(Qualified, Id);
}

void CImporter::Impl::importCMacro(clang::MacroInfo *Info, llvm::StringRef Name,
                                   llvm::StringRef NameSpace) {
  llvm::SmallString<64> Qualified;
  setQualifiedName(Qualified, NameSpace, Name, /*AlwaysSeparate=*/false);
  if (Info->isFunctionLike()) {
    SkippedMacros.insert(Qualified);
    return;
  }
  if (Hooks.hasConstant(Qualified))
    return;
  llvm::SmallVector<std::string, 8> Spellings;
  Spellings.reserve(Info->getNumTokens());
  clang::SourceManager &SourceManager = Parsed->Unit->getSourceManager();
  const clang::LangOptions &LangOpts = Parsed->Unit->getLangOpts();
  for (const clang::Token &Token : Info->tokens())
    Spellings.push_back(
        clang::Lexer::getSpelling(Token, SourceManager, LangOpts));
  if (Spellings.empty()) {
    SkippedMacros.insert(Qualified);
    if (!Name.starts_with("__"))
      Diagnostics.report(DiagnosticID::warn_c_macro_skipped, SourceLocation(),
                         {Qualified.str().str()});
    return;
  }

  if (Spellings.size() == 1 &&
      llvm::StringRef(Spellings[0]).starts_with("\"")) {
    std::string Bytes = decodeCStringLiteral(Spellings[0]);
    Bytes.push_back('\0');
    semir::TypeId Byte = Module.Types.addInteger(8);
    semir::TypeId Type = Module.Types.addArray(Byte, Bytes.size());
    semir::ConstantId Value = Module.Constants.addString(Type, Bytes);
    Hooks.addConstant(Qualified, Type, Value);
    return;
  }

  auto Value = MacroExpressionParser(Spellings, CMacroIntegers).parse();
  if (!Value) {
    SkippedMacros.insert(Qualified);
    if (!Name.starts_with("__"))
      Diagnostics.report(DiagnosticID::warn_c_macro_skipped, SourceLocation(),
                         {Qualified.str().str()});
    return;
  }
  CMacroIntegers[Name] = *Value;
  semir::TypeId Type = Module.Types.addInteger(
      *Value >= -2147483648LL && *Value <= 2147483647LL ? 32 : 64);
  semir::ConstantId Id = Module.Constants.addInteger(
      Type, llvm::APInt(Module.Types.get(Type).Data0,
                        static_cast<uint64_t>(*Value), true));
  Hooks.addConstant(Qualified, Type, Id);
}

void CImporter::Impl::importCFunction(clang::FunctionDecl *Decl,
                                      llvm::StringRef NameSpace) {
  if (Decl->getFormalLinkage() == clang::Linkage::Internal ||
      Decl->getFormalLinkage() == clang::Linkage::None)
    return;
  llvm::StringRef FunctionName = Decl->getName();
  if (FunctionName.empty())
    return;
  // Compiler intrinsics have no linkable symbol: clang lowers calls in its own
  // code generation, but importing the declaration would make the module call
  // an external function. Windows libraries declare their entry points with
  // __declspec(dllimport); intrinsics and other compiler-provided declarations
  // in system headers do not.
  if (TargetTriple.isWindowsMSVCEnvironment() &&
      !Decl->hasAttr<clang::DLLImportAttr>() &&
      (Decl->getBuiltinID() != 0 ||
       Parsed->Unit->getSourceManager().isInSystemHeader(Decl->getLocation())))
    return;
  llvm::SmallString<64> QualifiedName;
  setQualifiedName(QualifiedName, NameSpace, FunctionName,
                   /*AlwaysSeparate=*/false);
  if (Hooks.hasFunction(QualifiedName))
    return;

  // A function that takes or returns an incomplete record by value is a legal
  // declaration whose ABI cannot be computed. Such a value could never be
  // passed, so do not import a signature for it.
  auto IsIncompleteByValue = [](clang::QualType Type) {
    return !Type->isVoidType() && Type->isIncompleteType();
  };
  bool Incomplete = IsIncompleteByValue(Decl->getReturnType());
  for (clang::ParmVarDecl *Param : Decl->parameters())
    Incomplete |= IsIncompleteByValue(Param->getType());
  if (Incomplete) {
    Diagnostics.report(DiagnosticID::warn_c_function_skipped, SourceLocation(),
                       {FunctionName.str(), "a by-value type is incomplete"});
    return;
  }

  CRecordNamespace.assign(NameSpace.begin(), NameSpace.end());
  UnsupportedCType = false;
  semir::TypeId LogicalReturn = convertCType(Decl->getReturnType());
  bool Unsupported = UnsupportedCType;
  llvm::SmallVector<semir::TypeId, 8> LogicalParams;
  LogicalParams.reserve(Decl->getNumParams());
  for (clang::ParmVarDecl *Param : Decl->parameters()) {
    UnsupportedCType = false;
    LogicalParams.push_back(convertCType(Param->getType()));
    Unsupported |= UnsupportedCType;
  }
  UnsupportedCType = false;
  if (Unsupported) {
    Diagnostics.report(
        DiagnosticID::warn_c_function_skipped, SourceLocation(),
        {FunctionName.str(),
         "its signature uses a C type that cannot be represented"});
    return;
  }
  bool VarArg = Decl->isVariadic();

  auto SameSignature = [&](const ImportedCFunction &Entry) {
    if (Entry.VarArg != VarArg || Entry.Params.size() != LogicalParams.size() ||
        !structurallyEqual(Entry.ReturnType, LogicalReturn))
      return false;
    for (size_t I = 0; I != LogicalParams.size(); ++I)
      if (!structurallyEqual(Entry.Params[I], LogicalParams[I]))
        return false;
    return true;
  };
  auto RegisterNames = [&](semir::FunctionId Id) {
    if (!NameSpace.empty())
      Hooks.addFunction(QualifiedName, Id);
    else if (!Hooks.hasFunction(FunctionName))
      Hooks.addFunction(FunctionName, Id);
  };
  auto QualifyExportedWrapper = [&](semir::FunctionId Id) {
    if (Hooks.exportsDeclarations() && !NameSpace.empty())
      Module.Functions[Id.getRawEncoding()].Name =
          Module.Names.add(QualifiedName);
    return Id;
  };

  semir::FunctionId FirstExposed;
  std::optional<semir::FunctionId> ReuseReal;
  if (auto Existing = ImportedCFunctions.find(FunctionName);
      Existing != ImportedCFunctions.end()) {
    const ImportedCFunction &First = Existing->second;
    FirstExposed = First.Exposed;
    if (!SameSignature(First)) {
      Diagnostics.report(
          DiagnosticID::err_c_abi, SourceLocation(),
          {"C symbol '" + FunctionName.str() +
           "' is declared with incompatible types in different importC "
           "namespaces"});
      return;
    }
    bool Identical = First.ReturnType == LogicalReturn &&
                     First.Params.size() == LogicalParams.size() &&
                     llvm::equal(First.Params, LogicalParams);
    if (Identical) {
      // The C symbol is one declaration; expose it under this namespace too.
      RegisterNames(First.Exposed);
      return;
    }
    // The signatures agree structurally, but each importC statement created its
    // own named types. Reuse the one C declaration and give this namespace a
    // wrapper with its own logical types.
    ReuseReal = First.Real;
  }

  CAbiInfo ReturnAbi;
  llvm::SmallVector<CAbiInfo, 4> ParameterAbi;
  bool Supported = classifyFunctionAbi(Decl, LogicalReturn, LogicalParams,
                                       ReturnAbi, ParameterAbi);
  if (!Supported) {
    // The logical signature is only representable while every argument and
    // the return value are first-class LLVM values.
    auto IsRepresentable = [&](semir::TypeId Id, bool IsReturn) {
      semir::TypeKind Kind = Module.Types.get(Id).Kind;
      if (Kind == semir::TypeKind::Void)
        return IsReturn;
      return Kind != semir::TypeKind::Struct && Kind != semir::TypeKind::Array;
    };
    bool Representable = IsRepresentable(LogicalReturn, true);
    for (semir::TypeId Param : LogicalParams)
      Representable &= IsRepresentable(Param, false);
    if (!Representable) {
      Diagnostics.report(
          DiagnosticID::warn_c_function_skipped, SourceLocation(),
          {FunctionName.str(), "its ABI has no representable lowering"});
      return;
    }
    if (ReuseReal) {
      // A second logical declaration would carry the same C symbol name.
      Diagnostics.report(
          DiagnosticID::err_c_abi, SourceLocation(),
          {"C symbol '" + FunctionName.str() +
           "' cannot be shared across importC namespaces because its ABI has "
           "no representable lowering"});
      return;
    }
    warnFallback(FunctionName,
                 "aggregate classification is unavailable; importing the "
                 "logical signature");
    semir::TypeId LogicalType =
        Module.Types.addFunction(LogicalReturn, LogicalParams, VarArg);
    semir::Function Logical;
    Logical.Name = Module.Names.add(FunctionName);
    Logical.Type = LogicalType;
    Logical.IsDeclaration = true;
    Logical.IsExternal = true;
    semir::FunctionId LogicalId(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(std::move(Logical));
    semir::Function &Stored = Module.Functions[LogicalId.getRawEncoding()];
    Stored.ParamAttributes.resize(LogicalParams.size());
    Hooks.applyFunctionDefaults(Stored);
    RegisterNames(LogicalId);
    ImportedCFunction Entry;
    Entry.Exposed = LogicalId;
    Entry.Real = LogicalId;
    Entry.ReturnType = LogicalReturn;
    Entry.Params.assign(LogicalParams.begin(), LogicalParams.end());
    Entry.VarArg = VarArg;
    ImportedCFunctions[FunctionName] = std::move(Entry);
    return;
  }

  bool Aggregate = ReturnAbi.Aggregate || ReturnAbi.SRet || ReturnAbi.Ignored;
  for (const CAbiInfo &Info : ParameterAbi)
    Aggregate |= Info.Aggregate || Info.Indirect || Info.Ignored;

  if (ReuseReal) {
    if (!Aggregate) {
      Diagnostics.report(
          DiagnosticID::err_c_abi, SourceLocation(),
          {"C symbol '" + FunctionName.str() +
           "' is declared with incompatible types in different importC "
           "namespaces"});
      return;
    }
    semir::Function &Real = Module.Functions[ReuseReal->getRawEncoding()];
    semir::FunctionId Exposed = QualifyExportedWrapper(
        createCAbiWrapper(*ReuseReal, Real.Type, LogicalParams, ParameterAbi,
                          ReturnAbi, FunctionName));
    RegisterNames(Exposed);
    // Wrapper creation also registers the unqualified C name; keep it pointing
    // at the first namespace's wrapper.
    Hooks.addFunction(FunctionName, FirstExposed);
    return;
  }

  llvm::SmallVector<semir::TypeId, 8> AbiParams;
  AbiParams.reserve(ParameterAbi.size() + 1);
  if (ReturnAbi.SRet)
    AbiParams.push_back(Module.Types.addPointer(0));
  for (const CAbiInfo &Info : ParameterAbi) {
    if (Info.Ignored)
      continue;
    if (Info.Indirect) {
      AbiParams.push_back(Module.Types.addPointer(0));
    } else if (Info.Aggregate) {
      for (const CAbiPart &Part : Info.ParamParts)
        AbiParams.push_back(Part.Type);
    } else {
      AbiParams.push_back(Info.LogicalType);
    }
  }
  semir::TypeId AbiReturn =
      ReturnAbi.SRet || ReturnAbi.Ignored
          ? Module.VoidType
          : (ReturnAbi.Aggregate ? ReturnAbi.AbiReturn : ReturnAbi.LogicalType);
  semir::TypeId RealType =
      Module.Types.addFunction(AbiReturn, AbiParams, VarArg);
  semir::Function Real;
  Real.Name = Module.Names.add(FunctionName);
  Real.Type = RealType;
  Real.IsDeclaration = true;
  Real.IsExternal = true;
  semir::FunctionId RealId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(std::move(Real));
  semir::Function &StoredReal = Module.Functions[RealId.getRawEncoding()];
  addABIAttributes(StoredReal, ReturnAbi, ParameterAbi);
  Hooks.applyFunctionDefaults(StoredReal);

  semir::FunctionId Exposed = RealId;
  if (Aggregate) {
    Exposed = QualifyExportedWrapper(
        createCAbiWrapper(RealId, RealType, LogicalParams, ParameterAbi,
                          ReturnAbi, FunctionName));
  } else if (!Hooks.hasFunction(FunctionName)) {
    Hooks.addFunction(FunctionName, RealId);
  }
  if (!NameSpace.empty())
    Hooks.addFunction(QualifiedName, Exposed);
  ImportedCFunction Entry;
  Entry.Exposed = Exposed;
  Entry.Real = RealId;
  Entry.ReturnType = LogicalReturn;
  Entry.Params.assign(LogicalParams.begin(), LogicalParams.end());
  Entry.VarArg = VarArg;
  ImportedCFunctions[FunctionName] = std::move(Entry);
}

void CImporter::Impl::importCDeclarations(llvm::StringRef NameSpace) {
  clang::TranslationUnitDecl *TranslationUnit =
      Parsed->Unit->getASTContext().getTranslationUnitDecl();
  for (clang::Decl *Decl : TranslationUnit->decls()) {
    if (auto *Record = llvm::dyn_cast<clang::RecordDecl>(Decl))
      importCRecord(Record, NameSpace);
    else if (auto *Enum = llvm::dyn_cast<clang::EnumDecl>(Decl))
      importCEnum(Enum, NameSpace);
    else if (auto *Typedef = llvm::dyn_cast<clang::TypedefNameDecl>(Decl))
      importCTypedef(Typedef, NameSpace);
  }
  for (clang::Decl *Decl : TranslationUnit->decls()) {
    if (auto *Var = llvm::dyn_cast<clang::VarDecl>(Decl))
      importCVar(Var, NameSpace);
    else if (auto *Function = llvm::dyn_cast<clang::FunctionDecl>(Decl))
      importCFunction(Function, NameSpace);
  }

  clang::Preprocessor &Preprocessor = Parsed->Unit->getPreprocessor();
  if (clang::PreprocessingRecord *Record =
          Preprocessor.getPreprocessingRecord()) {
    for (clang::PreprocessedEntity *Entity : *Record) {
      auto *Macro = llvm::dyn_cast<clang::MacroDefinitionRecord>(Entity);
      if (!Macro)
        continue;
      const clang::IdentifierInfo *Name = Macro->getName();
      if (!Name)
        continue;
      if (clang::MacroInfo *Info = Preprocessor.getMacroInfo(Name))
        importCMacro(Info, Name->getName(), NameSpace);
    }
  }
}

} // namespace pllvm::codegen
