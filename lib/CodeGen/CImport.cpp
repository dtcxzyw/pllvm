// SPDX-License-Identifier: Apache-2.0
#include "pllvm/CodeGen/CImport.h"

#include "pllvm/Support/Version.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/RecordLayout.h"
#include "clang/AST/Type.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticIDs.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/FileManager.h"
#include "clang/Basic/LangStandard.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Basic/Version.h"
#include "clang/CodeGen/CGFunctionInfo.h"
#include "clang/CodeGen/CodeGenABITypes.h"
#include "clang/CodeGen/ModuleBuilder.h"
#include "clang/Frontend/ASTUnit.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Frontend/FrontendOptions.h"
#include "clang/Lex/HeaderSearchOptions.h"
#include "clang/Lex/Lexer.h"
#include "clang/Lex/MacroInfo.h"
#include "clang/Lex/PreprocessingRecord.h"
#include "clang/Lex/Preprocessor.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "clang/Serialization/PCHContainerOperations.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#if defined(__unix__) || defined(__APPLE__)
#include <csetjmp>
#include <csignal>
#include <pthread.h>
#include <ucontext.h>
#endif

#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace pllvm::codegen {

static uint64_t hashHeaderContents(llvm::StringRef Contents) {
  uint64_t Hash = 1469598103934665603ull;
  Hash ^= Contents.size();
  Hash *= 1099511628211ull;
  for (char C : Contents) {
    Hash ^= static_cast<unsigned char>(C);
    Hash *= 1099511628211ull;
  }
  return Hash;
}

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

/// Sets Out to the name importC registers for a declaration: the namespace, a
/// '.', and the declaration name. Type declarations keep the separator even
/// for an empty namespace; value declarations drop it.
static void setQualifiedName(llvm::SmallVectorImpl<char> &Out,
                             llvm::StringRef NameSpace, llvm::StringRef Name,
                             bool AlwaysSeparate) {
  Out.clear();
  Out.append(NameSpace.begin(), NameSpace.end());
  if (AlwaysSeparate || !NameSpace.empty())
    Out.push_back('.');
  Out.append(Name.begin(), Name.end());
}

/// Directories searched for a header named by importC, in lookup order.
static void
collectHeaderDirectories(const CImportOptions &Options,
                         llvm::SmallVectorImpl<llvm::StringRef> &Directories) {
  Directories.push_back(Options.SourceDirectory);
  for (const std::string &Path : Options.IncludePaths)
    Directories.push_back(Path);
  for (const std::string &Path : Options.SystemIncludePaths)
    Directories.push_back(Path);
  Directories.push_back("/usr/local/include");
  Directories.push_back("/usr/include/x86_64-linux-gnu");
  Directories.push_back("/usr/include");
}

static llvm::SmallString<256>
resolveHeaderPath(llvm::ArrayRef<llvm::StringRef> Directories,
                  llvm::StringRef Header) {
  llvm::SmallString<256> HeaderPath(Header);
  if (llvm::sys::path::is_absolute(HeaderPath))
    return HeaderPath;
  for (llvm::StringRef Directory : Directories) {
    if (Directory.empty())
      continue;
    llvm::SmallString<256> Candidate(Directory);
    llvm::sys::path::append(Candidate, Header);
    if (llvm::sys::fs::exists(Candidate))
      return Candidate;
  }
  return HeaderPath;
}

/// Cache key for a scalar C ABI signature. Only non-aggregate signatures are
/// cached because classifying an aggregate can add anonymous types to the
/// module, which must happen once per signature as before.
static uint64_t scalarSignatureKey(semir::TypeId ReturnType,
                                   llvm::ArrayRef<semir::TypeId> Params) {
  uint64_t Key = ReturnType.getRawEncoding();
  Key = llvm::hash_combine(Key, Params.size());
  for (semir::TypeId Param : Params)
    Key = llvm::hash_combine(Key, Param.getRawEncoding());
  return Key;
}

namespace {

/// Evaluates the integer expression formed by a macro's token spellings.
/// Macros are visited in preprocessing order, so an expression can refer to an
/// integer macro that was imported earlier.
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
    bool IdentifierStart = (Text[0] >= 'a' && Text[0] <= 'z') ||
                           (Text[0] >= 'A' && Text[0] <= 'Z') || Text[0] == '_';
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

/// Forwards clang diagnostics into the pllvm diagnostic engine. C import is
/// best-effort: declarations that cannot be represented are reported by the
/// importer and skipped, not treated as fatal compiler errors.
class ImportDiagnosticConsumer : public clang::DiagnosticConsumer {
public:
  ImportDiagnosticConsumer(DiagnosticEngine &Diagnostics,
                           llvm::StringRef Prefix, bool ReportErrors = true)
      : Diagnostics(Diagnostics), Prefix(Prefix.str()),
        ReportErrors(ReportErrors) {}

  void HandleDiagnostic(clang::DiagnosticsEngine::Level Level,
                        const clang::Diagnostic &Info) override {
    if (Level < clang::DiagnosticsEngine::Error)
      return;
    if (!ReportErrors)
      return;
    llvm::SmallString<256> Message;
    Info.FormatDiagnostic(Message);
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {Prefix + Message.str().str()});
  }

private:
  DiagnosticEngine &Diagnostics;
  std::string Prefix;
  bool ReportErrors;
};

struct NullCImportHooks : CImportHooks {
  bool hasFunction(llvm::StringRef) const override { return false; }
  void addFunction(llvm::StringRef, semir::FunctionId) override {}
  bool hasGlobal(llvm::StringRef) const override { return false; }
  void addGlobal(llvm::StringRef, semir::GlobalId) override {}
  bool hasConstant(llvm::StringRef) const override { return false; }
  void addConstant(llvm::StringRef, semir::TypeId, semir::ConstantId) override {
  }
  void addNamedType(llvm::StringRef, semir::TypeId) override {}
  void applyFunctionDefaults(semir::Function &) override {}
  bool exportsDeclarations() const override { return false; }
};

struct ParsedUnit {
  std::unique_ptr<clang::ASTUnit> Unit;
  std::unique_ptr<llvm::LLVMContext> Context;
  std::unique_ptr<clang::CodeGenerator> CodeGen;
  clang::CodeGen::CodeGenModule *CGM = nullptr;
  llvm::IntrusiveRefCntPtr<clang::DiagnosticsEngine> Diagnostics;
  std::shared_ptr<clang::PCHContainerOperations> PCHContainerOps;
  std::shared_ptr<clang::CompilerInvocation> Invocation;

  ~ParsedUnit() = default;
};

} // namespace

struct CImporter::Impl {
  Impl(semir::Module &Module, CImportOptions CImportOpts, CImportHooks &Hooks,
       DiagnosticEngine &Diagnostics)
      : Module(Module), Options(std::move(CImportOpts)), Hooks(Hooks),
        Diagnostics(Diagnostics) {
    std::string Triple = Options.TargetTriple;
    if (Triple.empty())
      Triple = llvm::sys::getDefaultTargetTriple();
    TargetTriple = llvm::Triple(Triple);
    PointerWidth = TargetTriple.isArch64Bit() ? 64 : 32;
  }

  semir::Module &Module;
  CImportOptions Options;
  CImportHooks &Hooks;
  DiagnosticEngine &Diagnostics;
  unsigned PointerWidth = 64;
  llvm::Triple TargetTriple;
  clang::ASTContext *AST = nullptr;
  ParsedUnit *Parsed = nullptr;
  /// Data layout of the target used by every parsed unit in this importer.
  std::optional<llvm::DataLayout> TargetDataLayout;

  llvm::StringSet<> SkippedMacros;
  llvm::StringMap<int64_t> CMacroIntegers;
  std::string CRecordNamespace;
  /// Set when convertCType had to substitute a placeholder for a C type it
  /// cannot represent. Callers skip the declaration instead of exporting the
  /// placeholder.
  bool UnsupportedCType = false;

  llvm::DenseMap<const clang::RecordDecl *, llvm::StringMap<semir::TypeId>>
      RecordTypes;
  llvm::DenseMap<const clang::EnumDecl *, llvm::StringMap<semir::TypeId>>
      EnumTypes;
  llvm::DenseSet<const clang::RecordDecl *> FilledRecords;

  /// Cached results of scalar signature classification. Each entry keeps the
  /// full key so a hash collision can never return another signature's ABI.
  struct ScalarSignature {
    semir::TypeId ReturnType;
    llvm::SmallVector<semir::TypeId, 4> Params;
    CAbiInfo ReturnAbi;
    llvm::SmallVector<CAbiInfo, 4> ParameterAbi;
  };
  llvm::DenseMap<uint64_t, llvm::SmallVector<ScalarSignature, 1>>
      ScalarSignatures;

  uint64_t getTypeSize(semir::TypeId Type) const {
    return semir::getTypeSize(Module, Type, PointerWidth);
  }
  const llvm::DataLayout &dataLayout();

  semir::TypeId convertCType(clang::QualType Type);
  semir::TypeId convertLLVMType(llvm::Type *Type);
  struct CRecordLayout {
    llvm::SmallVector<semir::TypeId, 0> Fields;
    llvm::SmallVector<semir::NameId, 0> FieldNames;
    bool Packed = false;
  };
  CRecordLayout buildCRecordLayout(clang::RecordDecl *Decl);
  void makeStorageFields(uint64_t Size, uint64_t Align,
                         llvm::SmallVectorImpl<semir::TypeId> &Fields);
  semir::TypeId getRecordType(clang::RecordDecl *Decl);
  semir::TypeId getEnumType(clang::EnumDecl *Decl);
  void fillRecordType(clang::RecordDecl *Decl, semir::TypeId Type);

  bool isCAbiAggregate(semir::TypeId Type) const;
  bool classifyCAbiSignature(semir::TypeId ReturnType,
                             llvm::ArrayRef<semir::TypeId> Params,
                             CAbiInfo &ReturnAbi,
                             llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi);
  bool classifyFunctionAbi(clang::FunctionDecl *Function,
                           semir::TypeId LogicalReturn,
                           llvm::ArrayRef<semir::TypeId> LogicalParams,
                           CAbiInfo &ReturnAbi,
                           llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi);
  bool classifyValue(const clang::CodeGen::ABIArgInfo &Info, bool IsReturn,
                     clang::QualType CType, semir::TypeId Logical,
                     CAbiInfo &Result);
  bool fillCoercedParts(llvm::Type *Coerced, semir::TypeId Logical,
                        CAbiInfo &Result, bool IsReturn);
  bool sameShape(semir::TypeId A, semir::TypeId B) const;
  /// Structural type equality used to recognize the same C symbol imported
  /// under more than one namespace. Named types compare by shape because each
  /// translation unit creates its own named types.
  bool structurallyEqual(semir::TypeId A, semir::TypeId B) const;
  bool isHFA(semir::TypeId Type, unsigned &Members) const;
  bool isHFAImpl(semir::TypeId Type, unsigned &Members,
                 std::optional<semir::FloatKind> &Base) const;
  void warnFallback(llvm::StringRef Name, llvm::StringRef Reason) {
    Diagnostics.report(DiagnosticID::warn_c_abi_fallback, SourceLocation(),
                       {Name.str(), Reason.str()});
  }

  std::unique_ptr<ParsedUnit>
  parseTranslationUnit(llvm::StringRef Path, llvm::StringRef DiagnosticPrefix,
                       bool DetailedRecord, bool ForExport);
  std::unique_ptr<ParsedUnit>
  parseExportSource(llvm::StringRef Source,
                    llvm::StringRef DiagnosticPrefix = "C ABI classifier: ");
  bool collectLayouts(llvm::StringRef Source, CImportLayouts &Layouts);
  void initializeCodeGen(ParsedUnit &Parsed);
  std::shared_ptr<clang::CompilerInvocation>
  makeInvocation(llvm::StringRef Path, bool DetailedRecord);
  bool loadCachedUnit(ParsedUnit &Parsed, llvm::StringRef CachePath,
                      clang::CompilerInvocation &Invocation);
  bool saveCachedUnit(ParsedUnit &Parsed, llvm::StringRef CachePath);
  llvm::SmallVector<std::pair<std::string, uint64_t>, 16>
  collectDependencies(ParsedUnit &Parsed);
  bool dependenciesMatch(llvm::StringRef DependencyPath);
  void writeDependencyFile(ParsedUnit &Parsed, llvm::StringRef DependencyPath);

  void importCRecord(clang::RecordDecl *Decl, llvm::StringRef NameSpace);
  void importCEnum(clang::EnumDecl *Decl, llvm::StringRef NameSpace);
  void importCTypedef(clang::TypedefNameDecl *Decl, llvm::StringRef NameSpace);
  void importCVar(clang::VarDecl *Decl, llvm::StringRef NameSpace);
  void importCMacro(clang::MacroInfo *Info, llvm::StringRef Name,
                    llvm::StringRef NameSpace);
  void importCDeclarations(llvm::StringRef NameSpace,
                           llvm::StringRef HeaderPath);
  void importCFunction(clang::FunctionDecl *Decl, llvm::StringRef NameSpace);
  void importCHeaders(llvm::ArrayRef<std::string> Headers,
                      llvm::StringRef NameSpace);

  void addABIAttributes(semir::Function &Function, const CAbiInfo &ReturnAbi,
                        llvm::ArrayRef<CAbiInfo> ParameterAbi);
  void addTargetExtensionAttributes(semir::Function &Function);
  std::pair<bool, bool> targetExtension(semir::TypeId Type, bool IsReturn);

  llvm::DenseMap<uint64_t, std::pair<bool, bool>> ExtensionCache;

  /// C symbols already imported, keyed by their unqualified C name. These
  /// survive across importC statements so the same C symbol imported under two
  /// namespaces resolves to one declaration.
  struct ImportedCFunction {
    /// Function exposed to pllvm source (a wrapper for aggregate ABIs, or the
    /// declaration itself when the logical signature is used directly).
    semir::FunctionId Exposed;
    /// The declaration carrying the C ABI and the unqualified C symbol name.
    semir::FunctionId Real;
    semir::TypeId ReturnType;
    llvm::SmallVector<semir::TypeId, 4> Params;
    bool VarArg = false;
  };
  llvm::StringMap<ImportedCFunction> ImportedCFunctions;
  llvm::StringMap<semir::GlobalId> ImportedCGlobals;

  void createCExportWrapper(semir::FunctionId SourceId,
                            llvm::ArrayRef<CAbiInfo> ParameterAbi,
                            CAbiInfo ReturnAbi);
  semir::FunctionId
  createCAbiWrapper(semir::FunctionId RealFunction, semir::TypeId RealType,
                    llvm::ArrayRef<semir::TypeId> LogicalParams,
                    llvm::ArrayRef<CAbiInfo> ParameterAbi, CAbiInfo ReturnAbi,
                    llvm::StringRef SourceName);
  bool buildCAbiSource(semir::TypeId ReturnType,
                       llvm::ArrayRef<semir::TypeId> Params,
                       std::string &Source, std::string &Error);
};

const llvm::DataLayout &CImporter::Impl::dataLayout() {
  if (!TargetDataLayout)
    TargetDataLayout.emplace(AST->getTargetInfo().getDataLayoutString());
  return *TargetDataLayout;
}

void CImporter::Impl::makeStorageFields(
    uint64_t Size, uint64_t Align,
    llvm::SmallVectorImpl<semir::TypeId> &Fields) {
  if (Size == 0)
    Size = 1;
  semir::TypeId Byte = Module.Types.addInteger(8);
  Fields.push_back(Module.Types.addArray(Byte, Size));
  if (Align <= 1 || (Align & (Align - 1)) != 0)
    return;
  semir::TypeId Unit;
  if (Align <= 16) {
    Unit = Module.Types.addInteger(static_cast<unsigned>(Align * 8));
  } else {
    // Integer types stop at 128 bits; a vector of bytes gives the data layout
    // a zero-length field with an alignment above 16 bytes. LLVM vectors are
    // limited to 2^23 elements.
    if (Align > (1u << 23))
      return;
    Unit = Module.Types.addVector(Byte, static_cast<unsigned>(Align), false);
  }
  Fields.push_back(Module.Types.addArray(Unit, 0));
}

semir::TypeId CImporter::Impl::convertLLVMType(llvm::Type *Type) {
  if (Type->isVoidTy())
    return Module.VoidType;
  if (auto *Int = llvm::dyn_cast<llvm::IntegerType>(Type))
    return Module.Types.addInteger(Int->getBitWidth());
  if (Type->isHalfTy())
    return Module.Types.addFloat(semir::FloatKind::Half);
  if (Type->isBFloatTy())
    return Module.Types.addFloat(semir::FloatKind::BFloat);
  if (Type->isFloatTy())
    return Module.Types.addFloat(semir::FloatKind::Float);
  if (Type->isDoubleTy())
    return Module.Types.addFloat(semir::FloatKind::Double);
  if (Type->isX86_FP80Ty())
    return Module.Types.addFloat(semir::FloatKind::X86_FP80);
  if (Type->isFP128Ty())
    return Module.Types.addFloat(semir::FloatKind::FP128);
  if (Type->isPPC_FP128Ty())
    return Module.Types.addFloat(semir::FloatKind::PPC_FP128);
  if (Type->isPointerTy())
    return Module.Types.addPointer(0);
  if (auto *Array = llvm::dyn_cast<llvm::ArrayType>(Type))
    return Module.Types.addArray(convertLLVMType(Array->getElementType()),
                                 Array->getNumElements());
  if (auto *Vector = llvm::dyn_cast<llvm::VectorType>(Type)) {
    llvm::ElementCount Count = Vector->getElementCount();
    return Module.Types.addVector(convertLLVMType(Vector->getElementType()),
                                  Count.getKnownMinValue(), Count.isScalable());
  }
  if (auto *Struct = llvm::dyn_cast<llvm::StructType>(Type)) {
    llvm::SmallVector<semir::TypeId, 8> Fields;
    Fields.reserve(Struct->getNumElements());
    for (llvm::Type *Element : Struct->elements())
      Fields.push_back(convertLLVMType(Element));
    return Module.Types.addStruct(Fields, Struct->isPacked(), semir::NameId());
  }
  return semir::TypeId();
}

semir::TypeId CImporter::Impl::getRecordType(clang::RecordDecl *Decl) {
  llvm::StringMap<semir::TypeId> &ByNamespace = RecordTypes[Decl];
  auto [Existing, Inserted] = ByNamespace.try_emplace(CRecordNamespace);
  if (!Inserted)
    return Existing->second;
  llvm::StringRef Name = Decl->getName();
  llvm::SmallString<64> Qualified;
  semir::NameId QualifiedName;
  if (!Name.empty()) {
    setQualifiedName(Qualified, CRecordNamespace, Name,
                     /*AlwaysSeparate=*/true);
    QualifiedName = Module.Names.add(Qualified);
  }
  semir::TypeId Type = Module.Types.addNamedStruct(QualifiedName);
  Existing->second = Type;
  if (!Name.empty())
    Hooks.addNamedType(Qualified, Type);
  return Type;
}

semir::TypeId CImporter::Impl::getEnumType(clang::EnumDecl *Decl) {
  llvm::StringMap<semir::TypeId> &ByNamespace = EnumTypes[Decl];
  auto [Existing, Inserted] = ByNamespace.try_emplace(CRecordNamespace);
  if (!Inserted)
    return Existing->second;
  clang::QualType Underlying = Decl->getIntegerType();
  semir::TypeId Type = Underlying.isNull() ? Module.Types.addInteger(32)
                                           : convertCType(Underlying);
  Existing->second = Type;
  llvm::StringRef Name = Decl->getName();
  if (!Name.empty()) {
    llvm::SmallString<64> Qualified;
    setQualifiedName(Qualified, CRecordNamespace, Name,
                     /*AlwaysSeparate=*/true);
    Hooks.addNamedType(Qualified, Type);
  }
  return Type;
}

void CImporter::Impl::fillRecordType(clang::RecordDecl *Decl,
                                     semir::TypeId Type) {
  if (!Decl->isCompleteDefinition() || !FilledRecords.insert(Decl).second)
    return;
  CRecordLayout Layout = buildCRecordLayout(Decl);
  Module.Types.setStructBody(Type, Layout.Fields, Layout.Packed,
                             Layout.FieldNames);
  Module.Types.setStructOpaque(Type, false);
}

semir::TypeId CImporter::Impl::convertCType(clang::QualType Type) {
  Type = Type.getCanonicalType();
  if (Type.isNull()) {
    UnsupportedCType = true;
    return Module.Types.addInteger(32);
  }
  if (Type->isVoidType())
    return Module.VoidType;
  if (Type->isBooleanType())
    return Module.Types.addInteger(1);
  // Atomic types have the same representation and ABI as their value type.
  if (auto *Atomic = Type->getAs<clang::AtomicType>())
    return convertCType(Atomic->getValueType());
  // C complex values are two adjacent real components. Clang's ABI
  // classification still sees the original C type, so an anonymous struct
  // keeps the logical size and alignment without losing ABI information.
  if (auto *Complex = Type->getAs<clang::ComplexType>()) {
    semir::TypeId Element = convertCType(Complex->getElementType());
    if (UnsupportedCType)
      return Element;
    return Module.Types.addStruct({Element, Element}, false, semir::NameId());
  }
  if (Type->isIntegerType()) {
    if (Type->isEnumeralType()) {
      auto *Enum = llvm::cast<clang::EnumType>(Type)->getDecl();
      return getEnumType(Enum);
    }
    unsigned Width = AST->getIntWidth(Type);
    if (Width == 0)
      Width = static_cast<unsigned>(
          AST->getTypeSizeInChars(Type).getQuantity() * 8);
    return Module.Types.addInteger(Width);
  }
  if (Type->isRealFloatingType()) {
    const llvm::fltSemantics *Semantics = nullptr;
    if (Type->isSpecificBuiltinType(clang::BuiltinType::Half) ||
        Type->isSpecificBuiltinType(clang::BuiltinType::Float16))
      return Module.Types.addFloat(semir::FloatKind::Half);
    if (Type->isSpecificBuiltinType(clang::BuiltinType::BFloat16))
      return Module.Types.addFloat(semir::FloatKind::BFloat);
    if (Type->isSpecificBuiltinType(clang::BuiltinType::Float))
      return Module.Types.addFloat(semir::FloatKind::Float);
    if (Type->isSpecificBuiltinType(clang::BuiltinType::Double))
      return Module.Types.addFloat(semir::FloatKind::Double);
    if (Type->isSpecificBuiltinType(clang::BuiltinType::Float128))
      return Module.Types.addFloat(semir::FloatKind::FP128);
    if (Type->isSpecificBuiltinType(clang::BuiltinType::LongDouble))
      Semantics = &AST->getTargetInfo().getLongDoubleFormat();
    else if (Type->isSpecificBuiltinType(clang::BuiltinType::Ibm128))
      Semantics = &AST->getTargetInfo().getIbm128Format();
    if (Semantics == &llvm::APFloat::x87DoubleExtended())
      return Module.Types.addFloat(semir::FloatKind::X86_FP80);
    if (Semantics == &llvm::APFloat::IEEEquad())
      return Module.Types.addFloat(semir::FloatKind::FP128);
    if (Semantics == &llvm::APFloat::PPCDoubleDouble())
      return Module.Types.addFloat(semir::FloatKind::PPC_FP128);
    return Module.Types.addFloat(
        Type->isSpecificBuiltinType(clang::BuiltinType::LongDouble)
            ? semir::FloatKind::Double
            : semir::FloatKind::Float);
  }
  if (Type->isPointerType() || Type->isBlockPointerType() ||
      Type->isMemberPointerType() || Type->isObjCObjectPointerType())
    return Module.Types.addPointer(0);
  if (auto *Record = Type->getAs<clang::RecordType>()) {
    clang::RecordDecl *Decl = Record->getDecl();
    if (Decl->getName().empty()) {
      CRecordLayout Layout = buildCRecordLayout(Decl);
      return Module.Types.addStruct(Layout.Fields, Layout.Packed,
                                    semir::NameId());
    }
    semir::TypeId Named = getRecordType(Decl);
    fillRecordType(Decl, Named);
    return Named;
  }
  if (auto *Enum = Type->getAs<clang::EnumType>())
    return getEnumType(Enum->getDecl());
  if (auto *Array = Type->getAsArrayTypeUnsafe()) {
    if (auto *Constant = llvm::dyn_cast<clang::ConstantArrayType>(Array))
      return Module.Types.addArray(convertCType(Constant->getElementType()),
                                   Constant->getSize().getZExtValue());
    return Module.Types.addPointer(0);
  }
  if (auto *Vector = Type->getAs<clang::VectorType>()) {
    return Module.Types.addVector(convertCType(Vector->getElementType()),
                                  Vector->getNumElements(), false);
  }
  if (auto *Function = Type->getAs<clang::FunctionProtoType>()) {
    llvm::SmallVector<semir::TypeId, 8> Params;
    Params.reserve(Function->getNumParams());
    for (clang::QualType Param : Function->getParamTypes())
      Params.push_back(convertCType(Param));
    return Module.Types.addFunction(convertCType(Function->getReturnType()),
                                    Params, Function->isVariadic());
  }
  if (auto *Function = Type->getAs<clang::FunctionNoProtoType>())
    return Module.Types.addFunction(convertCType(Function->getReturnType()), {},
                                    true);
  UnsupportedCType = true;
  return Module.Types.addInteger(32);
}

CImporter::Impl::CRecordLayout
CImporter::Impl::buildCRecordLayout(clang::RecordDecl *Decl) {
  CRecordLayout Layout;
  const clang::ASTRecordLayout &RecordLayout =
      AST->getASTRecordLayout(Decl->getDefinition());
  uint64_t Size = RecordLayout.getSize().getQuantity();
  uint64_t Align = RecordLayout.getAlignment().getQuantity();
  struct Field {
    semir::TypeId Type;
    semir::NameId Name;
    uint64_t Offset = 0;
    uint64_t Size = 0;
    uint64_t Align = 1;
    bool BitField = false;
  };
  llvm::SmallVector<Field, 8> Fields;
  Fields.reserve(Decl->getNumFields());
  bool Unsupported = false;
  for (clang::FieldDecl *FieldDecl : Decl->fields()) {
    clang::QualType FieldType = FieldDecl->getType();
    Field Field;
    UnsupportedCType = false;
    Field.Type = convertCType(FieldType);
    Unsupported |= UnsupportedCType;
    if (!FieldDecl->getName().empty())
      Field.Name = Module.Names.add(FieldDecl->getName());
    Field.Size = AST->getTypeSizeInChars(FieldType).getQuantity();
    Field.Align = AST->getTypeAlignInChars(FieldType).getQuantity();
    Field.Offset = RecordLayout.getFieldOffset(FieldDecl->getFieldIndex()) / 8;
    Field.BitField = FieldDecl->isBitField();
    Fields.push_back(Field);
  }
  bool IsUnion = Decl->isUnion();
  bool HasBitField = false;
  bool HasFlexible = false;
  for (const Field &Field : Fields) {
    HasBitField |= Field.BitField;
    if (Field.Size == 0)
      HasFlexible = true;
  }
  if (Unsupported || IsUnion || HasBitField || Fields.empty() || Size == 0 ||
      HasFlexible) {
    makeStorageFields(Size, Align, Layout.Fields);
    Layout.Packed = false;
    // The record itself is representable: its bytes and alignment are kept.
    UnsupportedCType = false;
    return Layout;
  }

  auto AlignUp = [](uint64_t Value, uint64_t Alignment) {
    if (Alignment <= 1)
      return Value;
    return (Value + Alignment - 1) / Alignment * Alignment;
  };
  uint64_t PackedOffset = 0;
  uint64_t NaturalOffset = 0;
  uint64_t MaxAlign = 1;
  bool PackedMatches = true;
  bool NaturalMatches = true;
  uint64_t PackedSize = 0;
  uint64_t NaturalSize = 0;
  for (const Field &Field : Fields) {
    PackedMatches &= Field.Offset == PackedOffset;
    NaturalOffset = AlignUp(NaturalOffset, Field.Align);
    NaturalMatches &= Field.Offset == NaturalOffset;
    PackedOffset += Field.Size;
    NaturalOffset += Field.Size;
    PackedSize = PackedOffset;
    NaturalSize = NaturalOffset;
    MaxAlign = std::max(MaxAlign, Field.Align);
  }
  NaturalSize = AlignUp(NaturalSize, MaxAlign);
  if (PackedMatches && Size == PackedSize && Align == 1) {
    Layout.Packed = true;
  } else if (!(NaturalMatches && Size == NaturalSize && Align == MaxAlign)) {
    makeStorageFields(Size, Align, Layout.Fields);
    Layout.Packed = false;
    UnsupportedCType = false;
    return Layout;
  }
  Layout.Fields.reserve(Fields.size());
  Layout.FieldNames.reserve(Fields.size());
  for (const Field &Field : Fields) {
    Layout.Fields.push_back(Field.Type);
    Layout.FieldNames.push_back(Field.Name);
  }
  UnsupportedCType = false;
  return Layout;
}

} // namespace pllvm::codegen

namespace pllvm::codegen {

std::shared_ptr<clang::CompilerInvocation>
CImporter::Impl::makeInvocation(llvm::StringRef Path, bool DetailedRecord) {
  auto Invocation = std::make_shared<clang::CompilerInvocation>();
  auto &FrontendOpts = Invocation->getFrontendOpts();
  FrontendOpts.Inputs.emplace_back(
      Path, clang::InputKind(clang::Language::C, clang::InputKind::Source,
                             false, clang::InputKind::HeaderUnit_None, true));
  FrontendOpts.ProgramAction = clang::frontend::ParseSyntaxOnly;

  auto &LangOpts = Invocation->getLangOpts();
  std::vector<std::string> Includes;
  clang::LangStandard::Kind Standard = clang::LangStandard::lang_gnu17;
  if (Options.Standard == "c99")
    Standard = clang::LangStandard::lang_c99;
  else if (Options.Standard == "gnu99")
    Standard = clang::LangStandard::lang_gnu99;
  else if (Options.Standard == "c11")
    Standard = clang::LangStandard::lang_c11;
  else if (Options.Standard == "gnu11")
    Standard = clang::LangStandard::lang_gnu11;
  else if (Options.Standard == "c17" || Options.Standard == "c18")
    Standard = clang::LangStandard::lang_c17;
  else if (Options.Standard == "gnu17" || Options.Standard == "gnu18")
    Standard = clang::LangStandard::lang_gnu17;
  clang::LangOptions::setLangDefaults(LangOpts, clang::Language::C,
                                      TargetTriple, Includes, Standard);

  auto &TargetOpts = Invocation->getTargetOpts();
  TargetOpts.Triple = TargetTriple.str();
  if (TargetTriple.isRISCV()) {
    TargetOpts.ABI = TargetTriple.isArch64Bit() ? "lp64d" : "ilp32d";
    TargetOpts.Features.push_back("+f");
    TargetOpts.Features.push_back("+d");
  }

  auto &HeaderSearch = Invocation->getHeaderSearchOpts();
  llvm::SmallString<256> ClangPath(PLLVM_CLANG_PATH);
  llvm::SmallString<256> ClangBin(llvm::sys::path::parent_path(ClangPath));
  llvm::SmallString<256> ClangPrefix(llvm::sys::path::parent_path(ClangBin));
  llvm::SmallString<256> ResourceDir(ClangPrefix);
  llvm::sys::path::append(ResourceDir, "lib", "clang",
                          CLANG_VERSION_MAJOR_STRING, "include");
  HeaderSearch.ResourceDir = ResourceDir.str();
  HeaderSearch.AddPath(ResourceDir, clang::frontend::System, false, false);
  if (!Options.SourceDirectory.empty())
    HeaderSearch.AddPath(Options.SourceDirectory, clang::frontend::Quoted,
                         false, false);
  for (const std::string &Path : Options.IncludePaths)
    HeaderSearch.AddPath(Path, clang::frontend::Angled, false, false);
  for (const std::string &Path : Options.SystemIncludePaths)
    HeaderSearch.AddPath(Path, clang::frontend::System, false, false);
  HeaderSearch.AddPath("/usr/local/include", clang::frontend::System, false,
                       false);
  HeaderSearch.AddPath("/usr/include/x86_64-linux-gnu", clang::frontend::System,
                       false, false);
  HeaderSearch.AddPath("/usr/include", clang::frontend::System, false, false);

  Invocation->getCodeGenOpts().setSmallIntABICompat(
      clang::CodeGenOptions::SmallIntABICompatKind::Platform);
  auto &PreprocessorOpts = Invocation->getPreprocessorOpts();
  PreprocessorOpts.DetailedRecord = DetailedRecord;
  for (const std::string &Define : Options.Defines)
    PreprocessorOpts.addMacroDef(Define);
  return Invocation;
}

/// Reject headers that clang's C parser cannot handle safely. A `::` token in
/// a parenthesized expression loops forever: the type-specifier lookahead
/// delegates to the scope annotator, which does nothing in C, and then
/// recurses on the unchanged token (llvm/llvm-project#195367). `::` is only
/// valid as an attribute-namespace qualifier inside a C23 attribute
/// specification, so those tokens are accepted.
///
/// The scan covers the textual include closure because a stray token in an
/// included header reaches the same parser. Includes that need preprocessing
/// to resolve (#include_next, macro-expanded names, skipped conditional
/// branches) are not followed; the scan is conservative rather than complete.
namespace {

struct ScopeTokenScanContext {
  const clang::LangOptions &LangOpts;
  DiagnosticEngine &Diagnostics;
  llvm::SmallVector<llvm::StringRef, 16> BaseDirectories;
  llvm::StringSet<> Visited;
  unsigned Files = 0;
};

} // namespace

static constexpr unsigned MaxScopeScanDepth = 64;
static constexpr unsigned MaxScopeScanFiles = 4096;

static bool scanScopeTokenBuffer(
    ScopeTokenScanContext &Context, llvm::StringRef Data,
    llvm::SmallVectorImpl<std::pair<std::string, bool>> &Includes) {
  clang::Lexer Lexer(clang::SourceLocation(), Context.LangOpts, Data.begin(),
                     Data.begin(), Data.end());
  unsigned SquareDepth = 0;
  unsigned ConsecutiveSquares = 0;
  unsigned AttributeDepth = 0;
  bool ExpectIncludeKeyword = false;
  bool ExpectIncludeTarget = false;
  size_t IncludeLineEnd = 0;
  unsigned SkipUntil = 0;
  unsigned PreviousTokenEnd = 0;
  bool HavePreviousToken = false;
  clang::Token Tok;
  for (;;) {
    Lexer.LexFromRawLexer(Tok);
    if (Tok.is(clang::tok::eof))
      return false;
    unsigned TokenEnd = Lexer.getCurrentBufferOffset();
    unsigned TokenLength = Tok.getLength();
    unsigned TokenStart = TokenEnd >= TokenLength ? TokenEnd - TokenLength : 0;
    // Comments produce no tokens, so a hash token with only horizontal space or
    // comments between it and the previous token starts a directive.
    bool AtLineStart = !HavePreviousToken ||
                       Data.slice(PreviousTokenEnd, TokenStart).contains('\n');
    PreviousTokenEnd = TokenEnd;
    HavePreviousToken = true;
    if (TokenStart < SkipUntil)
      continue;
    if ((ExpectIncludeKeyword || ExpectIncludeTarget) &&
        TokenStart >= IncludeLineEnd) {
      ExpectIncludeKeyword = false;
      ExpectIncludeTarget = false;
    }
    if (Tok.is(clang::tok::hash) && AtLineStart) {
      IncludeLineEnd = Data.find('\n', TokenStart);
      if (IncludeLineEnd == llvm::StringRef::npos)
        IncludeLineEnd = Data.size();
      ExpectIncludeKeyword = true;
      ExpectIncludeTarget = false;
      continue;
    }
    if (Tok.is(clang::tok::l_square)) {
      ++SquareDepth;
      ++ConsecutiveSquares;
      // A `[[` pair opens a C23 attribute specifier, the only place where a
      // scope qualifier is legal in C. Brackets that merely continue an
      // earlier unbalanced declarator must not be mistaken for one.
      if (ConsecutiveSquares >= 2 && AttributeDepth == 0)
        AttributeDepth = SquareDepth;
      continue;
    }
    ConsecutiveSquares = 0;
    if (Tok.is(clang::tok::r_square)) {
      if (SquareDepth != 0)
        --SquareDepth;
      if (AttributeDepth != 0 && SquareDepth < AttributeDepth)
        AttributeDepth = 0;
      continue;
    }
    if (Tok.is(clang::tok::coloncolon) && AttributeDepth == 0) {
      Context.Diagnostics.report(DiagnosticID::err_c_import_scope_token,
                                 SourceLocation(), {});
      return true;
    }
    if (ExpectIncludeKeyword) {
      llvm::StringRef Spelling = Data.substr(TokenStart, TokenLength);
      if (Tok.is(clang::tok::raw_identifier) && Spelling == "include") {
        ExpectIncludeKeyword = false;
        ExpectIncludeTarget = true;
      } else {
        // #include_next, #define, #endif, and other directives.
        ExpectIncludeKeyword = false;
      }
      continue;
    }
    if (ExpectIncludeTarget) {
      ExpectIncludeTarget = false;
      if (Tok.is(clang::tok::string_literal)) {
        llvm::StringRef Text = Data.substr(TokenStart, TokenLength);
        if (Text.size() >= 2 && Text.front() == '"' && Text.back() == '"' &&
            !Text.contains('\\'))
          Includes.emplace_back(Text.slice(1, Text.size() - 1).str(), true);
      } else if (Tok.is(clang::tok::less)) {
        size_t Close = Data.find('>', TokenStart + 1);
        size_t LineEnd = Data.find('\n', TokenStart + 1);
        if (Close != llvm::StringRef::npos &&
            (LineEnd == llvm::StringRef::npos || Close < LineEnd)) {
          SkipUntil = static_cast<unsigned>(Close) + 1;
          llvm::StringRef Name = Data.slice(TokenStart + 1, Close).trim();
          if (!Name.contains('\\') && !Name.contains('"'))
            Includes.emplace_back(Name.str(), false);
        }
      }
    }
  }
}

static bool scanScopeTokenFile(ScopeTokenScanContext &Context,
                               llvm::StringRef Path, unsigned Depth) {
  llvm::SmallString<256> Canonical;
  if (llvm::sys::fs::real_path(Path, Canonical))
    Canonical = Path;
  if (!Context.Visited.insert(Canonical).second)
    return false;
  if (Depth > MaxScopeScanDepth || Context.Files >= MaxScopeScanFiles)
    return false;
  ++Context.Files;
  auto Buffer = llvm::MemoryBuffer::getFile(Path);
  if (!Buffer)
    return false;
  llvm::StringRef Data = (*Buffer)->getBuffer();
  // A coloncolon token is spelled by two adjacent ':' bytes that a backslash
  // newline could make adjacent in a buffer that does not spell "::", and a
  // trigraph could introduce that backslash. Skip lexing only when neither a
  // scope token nor an include directive can occur.
  bool MayHaveScope = Data.contains(':') || Data.contains('\\') ||
                      (Context.LangOpts.Trigraphs && Data.contains('?'));
  if (!MayHaveScope && !Data.contains("include"))
    return false;
  llvm::SmallVector<std::pair<std::string, bool>, 8> Includes;
  if (scanScopeTokenBuffer(Context, Data, Includes))
    return true;
  llvm::SmallString<256> Parent(Path);
  llvm::sys::path::remove_filename(Parent);
  for (const auto &Include : Includes) {
    llvm::SmallVector<llvm::StringRef, 20> Directories;
    if (Include.second)
      Directories.push_back(Parent);
    Directories.append(Context.BaseDirectories.begin(),
                       Context.BaseDirectories.end());
    llvm::SmallString<256> Resolved =
        resolveHeaderPath(Directories, Include.first);
    if (!llvm::sys::fs::exists(Resolved))
      continue;
    if (scanScopeTokenFile(Context, Resolved, Depth + 1))
      return true;
  }
  return false;
}

static bool hasStrayScopeToken(llvm::StringRef Path,
                               const clang::LangOptions &LangOpts,
                               const CImportOptions &Options,
                               DiagnosticEngine &Diagnostics) {
  ScopeTokenScanContext Context{LangOpts, Diagnostics, {}, {}, 0};
  collectHeaderDirectories(Options, Context.BaseDirectories);
  return scanScopeTokenFile(Context, Path, 0);
}

#if defined(__unix__) || defined(__APPLE__)

static uintptr_t currentStackLow() {
#if defined(__APPLE__)
  uintptr_t High =
      reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(pthread_self()));
  size_t Size = pthread_get_stacksize_np(pthread_self());
  return Size != 0 && High > Size ? High - Size : 0;
#else
  pthread_attr_t Attr;
  if (pthread_getattr_np(pthread_self(), &Attr) != 0)
    return 0;
  void *Base = nullptr;
  size_t Size = 0;
  uintptr_t Low = 0;
  if (pthread_attr_getstack(&Attr, &Base, &Size) == 0 && Base != nullptr)
    Low = reinterpret_cast<uintptr_t>(Base);
  pthread_attr_destroy(&Attr);
  return Low;
#endif
}

static uintptr_t interruptedStackPointer(void *Ctx) {
  auto *UC = static_cast<ucontext_t *>(Ctx);
#if defined(__APPLE__)
#if defined(__x86_64__)
  return UC->uc_mcontext->__ss.__rsp;
#elif defined(__aarch64__)
  return UC->uc_mcontext->__ss.__sp;
#else
  return 0;
#endif
#elif defined(__x86_64__)
  return UC->uc_mcontext.gregs[REG_RSP];
#elif defined(__aarch64__)
  return UC->uc_mcontext.sp;
#else
  return 0;
#endif
}

namespace {

/// Runs a clang parse with a recovery point for stack exhaustion. Some clang
/// parser productions recurse once per token without checking the remaining
/// stack, so a short header can run off the end of the stack. Upstream does not
/// expose a depth limit, so catch the SIGSEGV raised on the guard page, report
/// it, and abandon the parse. Other signals are re-raised so a real memory
/// error still crashes the process.
class StackOverflowRecovery {
public:
  StackOverflowRecovery() {
    StackLow = currentStackLow();
    if (StackLow == 0)
      return;
    stack_t Alt{};
    Alt.ss_sp = AltStack;
    Alt.ss_size = sizeof(AltStack);
    if (sigaltstack(&Alt, &PreviousAltStack) != 0)
      return;
    struct sigaction Action{};
    Action.sa_sigaction = &StackOverflowRecovery::handle;
    Action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&Action.sa_mask);
    if (sigaction(SIGSEGV, &Action, &PreviousAction) != 0) {
      sigaltstack(&PreviousAltStack, nullptr);
      return;
    }
    PreviousGuard = Current;
    Current = this;
    Installed = true;
  }

  ~StackOverflowRecovery() {
    if (!Installed)
      return;
    Current = PreviousGuard;
    sigaction(SIGSEGV, &PreviousAction, nullptr);
    sigaltstack(&PreviousAltStack, nullptr);
  }

  StackOverflowRecovery(const StackOverflowRecovery &) = delete;
  StackOverflowRecovery &operator=(const StackOverflowRecovery &) = delete;

  /// Returns false when the callback exhausted the stack.
  bool run(llvm::function_ref<void()> Fn) {
    if (!Installed) {
      Fn();
      return true;
    }
    if (sigsetjmp(Env, 1) != 0)
      return false;
    Fn();
    return true;
  }

private:
  static void handle(int Sig, siginfo_t *Info, void *Ctx) {
    (void)Info;
    StackOverflowRecovery *Guard = Current;
    if (Guard != nullptr && Guard->isStackOverflow(Ctx))
      siglongjmp(Guard->Env, 1);
    if (Guard != nullptr && Guard->Installed)
      sigaction(SIGSEGV, &Guard->PreviousAction, nullptr);
    raise(Sig);
  }

  bool isStackOverflow(void *Ctx) const {
    uintptr_t SP = interruptedStackPointer(Ctx);
    // The parser needs only a small part of the stack; being this close to the
    // lowest mapped page means the recursion is about to run off the end.
    return SP != 0 && SP < StackLow + 64 * 1024;
  }

  static thread_local StackOverflowRecovery *Current;
  static thread_local char AltStack[64 * 1024];

  sigjmp_buf Env;
  struct sigaction PreviousAction{};
  stack_t PreviousAltStack{};
  StackOverflowRecovery *PreviousGuard = nullptr;
  uintptr_t StackLow = 0;
  bool Installed = false;
};

thread_local StackOverflowRecovery *StackOverflowRecovery::Current = nullptr;
thread_local char StackOverflowRecovery::AltStack[64 * 1024];

} // namespace

#else

namespace {

class StackOverflowRecovery {
public:
  bool run(llvm::function_ref<void()> Fn) {
    Fn();
    return true;
  }
};
} // namespace
#endif

std::unique_ptr<ParsedUnit>
CImporter::Impl::parseTranslationUnit(llvm::StringRef Path,
                                      llvm::StringRef DiagnosticPrefix,
                                      bool DetailedRecord, bool ForExport) {
  (void)ForExport;
  auto Result = std::make_unique<ParsedUnit>();
  auto DiagOpts = std::make_shared<clang::DiagnosticOptions>();
  Result->Diagnostics = new clang::DiagnosticsEngine(
      new clang::DiagnosticIDs(), *DiagOpts,
      new ImportDiagnosticConsumer(Diagnostics, DiagnosticPrefix), true);
  Result->PCHContainerOps = std::make_shared<clang::PCHContainerOperations>();
  Result->Invocation = makeInvocation(Path, DetailedRecord);
  auto Invocation = Result->Invocation;
  if (hasStrayScopeToken(Path, Invocation->getLangOpts(), Options, Diagnostics))
    return nullptr;
  auto FileMgr = llvm::IntrusiveRefCntPtr<clang::FileManager>(
      new clang::FileManager(clang::FileSystemOptions()));
  StackOverflowRecovery Recovery;
  bool Completed = Recovery.run([&] {
    Result->Unit = clang::ASTUnit::LoadFromCompilerInvocation(
        Invocation, Result->PCHContainerOps, DiagOpts, Result->Diagnostics,
        FileMgr, /*OnlyLocalDecls=*/false, clang::CaptureDiagsKind::None);
  });
  if (!Completed) {
    // The clang parse was abandoned by a non-local jump, so the AST and
    // frontend state it had built cannot be reached or destroyed here. That is
    // inherent to recovering from an exhausted stack; the import fails with a
    // diagnostic instead of taking the compiler down.
    Diagnostics.report(DiagnosticID::err_c_import_stack_exhausted,
                       SourceLocation(), {});
    return nullptr;
  }
  if (!Result->Unit)
    return nullptr;
  // Clang builds a partial AST after a diagnostic error, and declarations in
  // it can carry error types. Code generation and ABI classification assume a
  // well-formed AST and crash on those types, so refuse to import a header
  // that does not compile.
  if (Result->Diagnostics->hasErrorOccurred())
    return nullptr;
  initializeCodeGen(*Result);
  return Result;
}

void CImporter::Impl::initializeCodeGen(ParsedUnit &Parsed) {
  Parsed.Context = std::make_unique<llvm::LLVMContext>();
  Parsed.CodeGen = clang::CreateLLVMCodeGen(
      Parsed.Unit->getDiagnostics(), "pllvm-c-import",
      Parsed.Unit->getFileManager().getVirtualFileSystemPtr(),
      Parsed.Invocation->getHeaderSearchOpts(),
      Parsed.Invocation->getPreprocessorOpts(),
      Parsed.Invocation->getCodeGenOpts(), *Parsed.Context);
  if (!Parsed.CodeGen)
    return;
  Parsed.CodeGen->Initialize(Parsed.Unit->getASTContext());
  Parsed.CGM = &Parsed.CodeGen->CGM();
}

std::unique_ptr<ParsedUnit>
CImporter::Impl::parseExportSource(llvm::StringRef Source,
                                   llvm::StringRef DiagnosticPrefix) {
  int Fd = -1;
  llvm::SmallString<256> Path;
  if (llvm::sys::fs::createTemporaryFile("pllvm-export", "c", Fd, Path))
    return nullptr;
  {
    llvm::raw_fd_ostream Stream(Fd, true);
    Stream << Source;
  }
  auto Result = parseTranslationUnit(Path, DiagnosticPrefix, false, true);
  llvm::sys::fs::remove(Path);
  return Result;
}

bool CImporter::Impl::isCAbiAggregate(semir::TypeId Type) const {
  semir::TypeKind Kind = Module.Types.get(Type).Kind;
  return Kind == semir::TypeKind::Struct || Kind == semir::TypeKind::Array ||
         Kind == semir::TypeKind::Vector;
}

bool CImporter::Impl::collectLayouts(llvm::StringRef Source,
                                     CImportLayouts &Layouts) {
  std::unique_ptr<ParsedUnit> Unit =
      parseExportSource(Source, "C API declaration error: ");
  if (!Unit)
    return false;
  Parsed = Unit.get();
  AST = &Unit->Unit->getASTContext();
  for (clang::Decl *Decl : AST->getTranslationUnitDecl()->decls()) {
    if (auto *Record = llvm::dyn_cast<clang::RecordDecl>(Decl)) {
      std::string Name = Record->getNameAsString();
      if (Name.empty())
        continue;
      CImportLayoutRecord Info;
      Info.Name = Name;
      Info.Union = Record->isUnion();
      if (Record->isCompleteDefinition()) {
        const clang::ASTRecordLayout &Layout = AST->getASTRecordLayout(Record);
        Info.Size = Layout.getSize().getQuantity();
        Info.Align = Layout.getAlignment().getQuantity();
        for (clang::FieldDecl *Field : Record->fields()) {
          CImportLayoutField Entry;
          Entry.Name = Field->getNameAsString();
          Entry.OffsetBits = Layout.getFieldOffset(Field->getFieldIndex());
          if (Field->isBitField())
            Entry.BitWidth = static_cast<int>(Field->getBitWidthValue());
          Info.Fields.push_back(std::move(Entry));
        }
      }
      Layouts.Records.push_back(std::move(Info));
    } else if (auto *Enum = llvm::dyn_cast<clang::EnumDecl>(Decl)) {
      std::string Name = Enum->getNameAsString();
      if (Name.empty())
        continue;
      CImportLayoutEnum Info;
      Info.Name = Name;
      clang::QualType Type = Enum->getIntegerType();
      if (!Type.isNull()) {
        Info.Size = AST->getTypeSizeInChars(Type).getQuantity();
        Info.Align = AST->getTypeAlignInChars(Type).getQuantity();
      }
      for (clang::EnumConstantDecl *Constant : Enum->enumerators()) {
        CImportLayoutEnumMember Member;
        Member.Name = Constant->getNameAsString();
        Member.Value = Constant->getInitVal().getSExtValue();
        Info.Members.push_back(std::move(Member));
      }
      Layouts.Enums.push_back(std::move(Info));
    } else if (auto *Typedef = llvm::dyn_cast<clang::TypedefNameDecl>(Decl)) {
      std::string Name = Typedef->getNameAsString();
      if (Name.empty())
        continue;
      CImportLayoutTypedef Info;
      Info.Name = Name;
      clang::QualType Type = Typedef->getUnderlyingType();
      Info.Size = AST->getTypeSizeInChars(Type).getQuantity();
      Info.Align = AST->getTypeAlignInChars(Type).getQuantity();
      Layouts.Typedefs.push_back(std::move(Info));
    }
  }
  Parsed = nullptr;
  AST = nullptr;
  return true;
}

bool CImporter::Impl::classifyValue(const clang::CodeGen::ABIArgInfo &Info,
                                    bool IsReturn, clang::QualType CType,
                                    semir::TypeId Logical, CAbiInfo &Result) {
  (void)CType;
  Result = CAbiInfo();
  Result.LogicalType = Logical;
  if (Logical.isValid() &&
      Module.Types.get(Logical).Kind != semir::TypeKind::Void) {
    Result.Size = getTypeSize(Logical);
    Result.Align = AST ? AST->getTypeAlignInChars(CType).getQuantity() : 1;
  } else {
    Result.Size = 0;
    Result.Align = 1;
  }
  Result.StorageSize = Result.Size;
  Result.Aggregate = Logical.isValid() && isCAbiAggregate(Logical);
  if (Info.isIgnore()) {
    Result.Ignored = true;
    return true;
  }
  if (Info.isExtend()) {
    Result.SignExt = Info.isSignExt();
    Result.ZeroExt = Info.isZeroExt();
    Result.InReg = Info.getInReg();
    if (!IsReturn && CType->isBooleanType() && TargetTriple.isX86() &&
        TargetTriple.isArch64Bit() && !TargetTriple.isOSWindows()) {
      Result.SignExt = false;
      Result.ZeroExt = false;
    }
    return true;
  }
  if (Info.isIndirect() || Info.isIndirectAliased()) {
    Result.InReg = Info.getInReg();
    Result.Indirect = true;
    Result.SRet = IsReturn;
    Result.ByVal = Info.isIndirect();
    Result.Align = Info.getIndirectAlign().getQuantity();
    Result.StorageSize = std::max(Result.StorageSize, Result.Size);
    return true;
  }
  if (Info.isInAlloca())
    return false;
  if (Info.isExpand()) {
    auto *Record = CType->getAs<clang::RecordType>();
    if (!Record)
      return false;
    const clang::ASTRecordLayout &Layout =
        AST->getASTRecordLayout(Record->getDecl()->getDefinition());
    llvm::SmallVectorImpl<CAbiPart> &Parts =
        IsReturn ? Result.ReturnParts : Result.ParamParts;
    Parts.reserve(Parts.size() + Record->getDecl()->getNumFields());
    for (clang::FieldDecl *Field : Record->getDecl()->fields()) {
      Parts.push_back(
          CAbiPart{convertCType(Field->getType()),
                   static_cast<uint64_t>(
                       Layout.getFieldOffset(Field->getFieldIndex()) / 8)});
    }
    Result.AbiReturn = Logical;
    return true;
  }
  if (Info.isDirect() || Info.isTargetSpecific() || Info.isCoerceAndExpand()) {
    if (Info.isDirect() || Info.isTargetSpecific())
      Result.InReg = Info.getInReg();
    llvm::Type *Coerced = Info.getCoerceToType();
    if (!Coerced) {
      if (Result.Aggregate) {
        llvm::SmallVectorImpl<CAbiPart> &Parts =
            IsReturn ? Result.ReturnParts : Result.ParamParts;
        Parts.push_back(CAbiPart{Logical, 0});
        Result.AbiReturn = Logical;
        if (IsReturn)
          Result.ParamParts = Result.ReturnParts;
      }
      return true;
    }
    if (TargetTriple.isAArch64() && Result.Aggregate) {
      unsigned Members = 0;
      if (isHFA(Logical, Members) && Members <= 4)
        Result.AlignStack = true;
    }
    bool OK = fillCoercedParts(Coerced, Logical, Result, IsReturn);
    if (OK && IsReturn)
      Result.ParamParts = Result.ReturnParts;
    return OK;
  }
  return false;
}

bool CImporter::Impl::sameShape(semir::TypeId A, semir::TypeId B) const {
  if (A == B)
    return true;
  const semir::Type &TA = Module.Types.get(A);
  const semir::Type &TB = Module.Types.get(B);
  if (TA.Kind != TB.Kind)
    return false;
  if (TA.Kind == semir::TypeKind::Struct) {
    if (TA.Data1 != TB.Data1)
      return false;
    auto FieldsA = Module.Types.getTypeList(TA.Data0, TA.Data1);
    auto FieldsB = Module.Types.getTypeList(TB.Data0, TB.Data1);
    for (size_t I = 0; I != FieldsA.size(); ++I)
      if (!sameShape(FieldsA[I], FieldsB[I]))
        return false;
    return true;
  }
  if (TA.Kind == semir::TypeKind::Array)
    return TA.Data1 == TB.Data1 &&
           sameShape(semir::TypeId(TA.Data0), semir::TypeId(TB.Data0));
  if (TA.Kind == semir::TypeKind::Vector)
    return TA.Data1 == TB.Data1 &&
           sameShape(semir::TypeId(TA.Data0), semir::TypeId(TB.Data0));
  return true;
}

bool CImporter::Impl::structurallyEqual(semir::TypeId A,
                                        semir::TypeId B) const {
  if (A == B)
    return true;
  const semir::Type &TA = Module.Types.get(A);
  const semir::Type &TB = Module.Types.get(B);
  if (TA.Kind != TB.Kind)
    return false;
  switch (TA.Kind) {
  case semir::TypeKind::Void:
  case semir::TypeKind::Label:
  case semir::TypeKind::Token:
  case semir::TypeKind::Metadata:
  case semir::TypeKind::X86AMX:
    return true;
  case semir::TypeKind::Integer:
  case semir::TypeKind::Byte:
  case semir::TypeKind::Float:
    return TA.Data0 == TB.Data0;
  case semir::TypeKind::Pointer:
    return TA.Data1 == TB.Data1;
  case semir::TypeKind::Array:
    return TA.Data1 == TB.Data1 &&
           structurallyEqual(semir::TypeId(TA.Data0), semir::TypeId(TB.Data0));
  case semir::TypeKind::Vector:
    return TA.Data1 == TB.Data1 && (TA.Flags & 1) == (TB.Flags & 1) &&
           structurallyEqual(semir::TypeId(TA.Data0), semir::TypeId(TB.Data0));
  case semir::TypeKind::Struct: {
    if ((TA.Flags & 3) != (TB.Flags & 3) || TA.Data1 != TB.Data1)
      return false;
    auto FieldsA = Module.Types.getTypeList(TA.Data0, TA.Data1);
    auto FieldsB = Module.Types.getTypeList(TB.Data0, TB.Data1);
    for (size_t I = 0; I != FieldsA.size(); ++I)
      if (!structurallyEqual(FieldsA[I], FieldsB[I]))
        return false;
    return true;
  }
  case semir::TypeKind::Function: {
    if ((TA.Flags & 1) != (TB.Flags & 1) ||
        !structurallyEqual(semir::TypeId(TA.Data0), semir::TypeId(TB.Data0)))
      return false;
    auto ParamsA = Module.Types.getTypeList(TA.Data1, TA.Data2);
    auto ParamsB = Module.Types.getTypeList(TB.Data1, TB.Data2);
    if (ParamsA.size() != ParamsB.size())
      return false;
    for (size_t I = 0; I != ParamsA.size(); ++I)
      if (!structurallyEqual(ParamsA[I], ParamsB[I]))
        return false;
    return true;
  }
  case semir::TypeKind::TargetExt: {
    if (Module.Names.get(semir::NameId(TA.Data0)) !=
        Module.Names.get(semir::NameId(TB.Data0)))
      return false;
    auto ParamsA = Module.Types.getTypeList(TA.Data1, TA.Data2);
    auto ParamsB = Module.Types.getTypeList(TB.Data1, TB.Data2);
    if (ParamsA.size() != ParamsB.size())
      return false;
    for (size_t I = 0; I != ParamsA.size(); ++I)
      if (!structurallyEqual(ParamsA[I], ParamsB[I]))
        return false;
    return Module.Types.getTargetExtIntegers(A) ==
           Module.Types.getTargetExtIntegers(B);
  }
  }
  return false;
}

bool CImporter::Impl::isHFA(semir::TypeId Type, unsigned &Members) const {
  std::optional<semir::FloatKind> Base;
  return isHFAImpl(Type, Members, Base);
}

bool CImporter::Impl::isHFAImpl(semir::TypeId Type, unsigned &Members,
                                std::optional<semir::FloatKind> &Base) const {
  const semir::Type &Record = Module.Types.get(Type);
  if (Record.Kind == semir::TypeKind::Float) {
    // A homogeneous aggregate uses one floating-point type throughout; mixing
    // float and double members is an ordinary composite, not an HFA.
    semir::FloatKind Kind = static_cast<semir::FloatKind>(Record.Data0);
    if (Base && *Base != Kind)
      return false;
    Base = Kind;
    Members = 1;
    return true;
  }
  if (Record.Kind == semir::TypeKind::Array) {
    unsigned ElementMembers = 0;
    if (!isHFAImpl(semir::TypeId(Record.Data0), ElementMembers, Base))
      return false;
    Members = static_cast<unsigned>(Record.Data1) * ElementMembers;
    return Members != 0 && Members <= 4;
  }
  if (Record.Kind != semir::TypeKind::Struct)
    return false;
  unsigned Count = 0;
  for (semir::TypeId Field :
       Module.Types.getTypeList(Record.Data0, Record.Data1)) {
    unsigned FieldMembers = 0;
    if (!isHFAImpl(Field, FieldMembers, Base))
      return false;
    Count += FieldMembers;
  }
  Members = Count;
  return Count != 0 && Count <= 4;
}

bool CImporter::Impl::fillCoercedParts(llvm::Type *Coerced,
                                       semir::TypeId Logical, CAbiInfo &Result,
                                       bool IsReturn) {
  semir::TypeId CoercedType = convertLLVMType(Coerced);
  if (!CoercedType.isValid())
    return false;
  if (IsReturn)
    Result.AbiReturn = CoercedType;
  llvm::SmallVectorImpl<CAbiPart> &Parts =
      IsReturn ? Result.ReturnParts : Result.ParamParts;
  const llvm::DataLayout &DataLayout = dataLayout();
  if (auto *Struct = llvm::dyn_cast<llvm::StructType>(Coerced)) {
    Parts.reserve(Parts.size() + Struct->getNumElements());
    unsigned HFAMembers = 0;
    if (TargetTriple.isRISCV() &&
        Module.Types.get(Logical).Kind == semir::TypeKind::Struct &&
        isHFA(Logical, HFAMembers)) {
      llvm::ArrayRef<semir::TypeId> Fields = Module.Types.getTypeList(
          Module.Types.get(Logical).Data0, Module.Types.get(Logical).Data1);
      if (Fields.size() == 1) {
        if (IsReturn)
          Result.AbiReturn = Fields.front();
        Parts.push_back(CAbiPart{Fields.front(), 0});
        return true;
      }
      if (IsReturn)
        Result.AbiReturn = CoercedType;
      const llvm::StructLayout *Layout = DataLayout.getStructLayout(Struct);
      for (unsigned I = 0; I != Fields.size() && I != Struct->getNumElements();
           ++I)
        Parts.push_back(CAbiPart{Fields[I], Layout->getElementOffset(I)});
      return true;
    }
    // A named coerce struct is the record type clang passes as one argument
    // (for example an ARM HFA). A literal coerce struct is expanded into one
    // argument per element (the x86, mips64, and loongarch64 convention).
    if (!TargetTriple.isRISCV() && Struct->hasName() &&
        sameShape(Logical, CoercedType)) {
      if (IsReturn)
        Result.AbiReturn = Logical;
      Parts.push_back(CAbiPart{Logical, 0});
      return true;
    }
    const llvm::StructLayout *Layout = DataLayout.getStructLayout(Struct);
    for (unsigned I = 0; I != Struct->getNumElements(); ++I) {
      semir::TypeId Element = convertLLVMType(Struct->getElementType(I));
      if (!Element.isValid())
        return false;
      Parts.push_back(CAbiPart{Element, Layout->getElementOffset(I)});
    }
  } else {
    Parts.push_back(CAbiPart{CoercedType, 0});
  }
  Result.StorageSize = std::max(Result.StorageSize, getTypeSize(CoercedType));
  if (IsReturn)
    Result.ParamParts = Result.ReturnParts;
  return true;
}

bool CImporter::Impl::classifyFunctionAbi(
    clang::FunctionDecl *Function, semir::TypeId LogicalReturn,
    llvm::ArrayRef<semir::TypeId> LogicalParams, CAbiInfo &ReturnAbi,
    llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi) {
  if (!Parsed || !Parsed->CGM || !AST)
    return false;
  auto *Proto = Function->getType()->getAs<clang::FunctionProtoType>();
  if (!Proto)
    return false;
  // Clang's ABI classification asks for the layout of every by-value record,
  // which is undefined for an incomplete type. C allows declaring a function
  // that takes or returns an incomplete record as long as it is never used, so
  // fall back to the logical signature instead of calling into codegen.
  auto IsIncompleteByValue = [](clang::QualType Type) {
    return !Type->isVoidType() && Type->isIncompleteType();
  };
  if (IsIncompleteByValue(Proto->getReturnType()))
    return false;
  for (clang::QualType Param : Proto->getParamTypes())
    if (IsIncompleteByValue(Param))
      return false;
  clang::CanQual<clang::FunctionProtoType> FunctionType =
      AST->getCanonicalType(Function->getType())
          .getAs<clang::FunctionProtoType>();
  const clang::CodeGen::CGFunctionInfo &FI =
      clang::CodeGen::arrangeFreeFunctionType(*Parsed->CGM, FunctionType);
  ReturnAbi = CAbiInfo();
  ReturnAbi.LogicalType = LogicalReturn;
  if (!classifyValue(FI.getReturnInfo(), true, Proto->getReturnType(),
                     LogicalReturn, ReturnAbi))
    return false;
  ParameterAbi.clear();
  ParameterAbi.resize(LogicalParams.size());
  for (unsigned I = 0; I != FI.arg_size() && I != LogicalParams.size(); ++I) {
    clang::QualType CType = Proto->getParamType(I);
    if (!classifyValue(FI.arguments()[I].info, false, CType, LogicalParams[I],
                       ParameterAbi[I]))
      return false;
  }
  return ParameterAbi.size() == FI.arg_size();
}

} // namespace pllvm::codegen

namespace pllvm::codegen {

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

void CImporter::Impl::importCDeclarations(llvm::StringRef NameSpace,
                                          llvm::StringRef HeaderPath) {
  (void)HeaderPath;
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

namespace pllvm::codegen {

llvm::SmallVector<std::pair<std::string, uint64_t>, 16>
CImporter::Impl::collectDependencies(ParsedUnit &Parsed) {
  llvm::SmallVector<std::pair<std::string, uint64_t>, 16> Dependencies;
  clang::SourceManager &SourceManager = Parsed.Unit->getSourceManager();
  for (auto It = SourceManager.fileinfo_begin();
       It != SourceManager.fileinfo_end(); ++It) {
    llvm::StringRef Path = It->first.getName();
    // Prefer the buffer clang already loaded; reading every transitive include
    // again after parsing is otherwise a second pass over the header set.
    if (std::optional<llvm::StringRef> Contents =
            It->second->getBufferDataIfLoaded()) {
      Dependencies.push_back({Path.str(), hashHeaderContents(*Contents)});
      continue;
    }
    auto Buffer = llvm::MemoryBuffer::getFile(Path);
    if (!Buffer)
      continue;
    Dependencies.push_back(
        {Path.str(), hashHeaderContents((*Buffer)->getBuffer())});
  }
  llvm::sort(Dependencies,
             [](const auto &A, const auto &B) { return A.first < B.first; });
  Dependencies.erase(llvm::unique(Dependencies,
                                  [](const auto &A, const auto &B) {
                                    return A.first == B.first;
                                  }),
                     Dependencies.end());
  return Dependencies;
}

bool CImporter::Impl::dependenciesMatch(llvm::StringRef DependencyPath) {
  auto Buffer = llvm::MemoryBuffer::getFile(DependencyPath);
  if (!Buffer)
    return false;
  llvm::SmallVector<llvm::StringRef, 32> Lines;
  (*Buffer)->getBuffer().split(Lines, '\n');
  if (Lines.empty() || Lines.front() != "pllvm.importC.deps.v1")
    return false;
  for (llvm::StringRef Line : llvm::ArrayRef(Lines).drop_front()) {
    Line = Line.rtrim();
    if (Line.empty())
      continue;
    auto Separator = Line.find('\t');
    if (Separator == llvm::StringRef::npos)
      return false;
    uint64_t Expected = 0;
    if (Line.take_front(Separator).getAsInteger(16, Expected))
      return false;
    auto File = llvm::MemoryBuffer::getFile(Line.drop_front(Separator + 1));
    if (!File || hashHeaderContents((*File)->getBuffer()) != Expected)
      return false;
  }
  return true;
}

void CImporter::Impl::writeDependencyFile(ParsedUnit &Parsed,
                                          llvm::StringRef DependencyPath) {
  std::error_code Error;
  llvm::raw_fd_ostream Stream(DependencyPath, Error);
  if (Error)
    return;
  Stream << "pllvm.importC.deps.v1\n";
  for (const auto &Dependency : collectDependencies(Parsed))
    Stream << llvm::utohexstr(Dependency.second) << '\t' << Dependency.first
           << '\n';
}

bool CImporter::Impl::saveCachedUnit(ParsedUnit &Parsed,
                                     llvm::StringRef CachePath) {
  return !Parsed.Unit->Save(CachePath);
}

bool CImporter::Impl::loadCachedUnit(ParsedUnit &Parsed,
                                     llvm::StringRef CachePath,
                                     clang::CompilerInvocation &Invocation) {
  Parsed.PCHContainerOps = std::make_shared<clang::PCHContainerOperations>();
  auto *Reader = Parsed.PCHContainerOps->getReaderOrNull("raw");
  if (!Reader)
    return false;
  auto DiagOpts = std::make_shared<clang::DiagnosticOptions>();
  Parsed.Diagnostics = new clang::DiagnosticsEngine(
      new clang::DiagnosticIDs(), *DiagOpts,
      new ImportDiagnosticConsumer(Diagnostics, "C header: ",
                                   /*ReportErrors=*/false),
      true);
  Parsed.Invocation = std::make_shared<clang::CompilerInvocation>(Invocation);
  Parsed.Unit = clang::ASTUnit::LoadFromASTFile(
      CachePath, *Reader, clang::ASTUnit::LoadEverything,
      llvm::vfs::getRealFileSystem(), DiagOpts, Parsed.Diagnostics,
      clang::FileSystemOptions(), Invocation.getHeaderSearchOpts(),
      &Invocation.getLangOpts(), /*OnlyLocalDecls=*/false,
      clang::CaptureDiagsKind::None);
  if (!Parsed.Unit)
    return false;
  initializeCodeGen(Parsed);
  return true;
}

void CImporter::Impl::importCHeaders(llvm::ArrayRef<std::string> Headers,
                                     llvm::StringRef NameSpace) {
  if (Headers.empty())
    return;
  // Every importC statement parses its own translation unit. Drop the state
  // that is only meaningful while converting one unit so a later statement
  // cannot resolve macros or reuse clang declaration addresses from an earlier
  // one.
  CRecordNamespace.clear();
  RecordTypes.clear();
  EnumTypes.clear();
  FilledRecords.clear();
  CMacroIntegers.clear();
  llvm::SmallVector<llvm::StringRef, 16> Directories;
  collectHeaderDirectories(Options, Directories);
  llvm::SmallVector<llvm::SmallString<256>, 0> Resolved;
  Resolved.reserve(Headers.size());
  for (const std::string &Header : Headers)
    Resolved.push_back(resolveHeaderPath(Directories, Header));
  llvm::SmallString<256> HeaderPath = Resolved.front();
  std::string HeaderText = Headers.front();
  size_t HeaderTextSize = HeaderText.size() + 2 * (Headers.size() - 1);
  for (const std::string &Header : Headers.drop_front())
    HeaderTextSize += Header.size();
  HeaderText.reserve(HeaderTextSize);
  for (size_t I = 1; I != Headers.size(); ++I)
    HeaderText += ", " + Headers[I];

  uint64_t CacheKey = 1469598103934665603ull;
  if (!Options.CacheDir.empty()) {
    llvm::SmallVector<std::string, 8> ArgumentStorage;
    ArgumentStorage.push_back("-x");
    ArgumentStorage.push_back("c-header");
    std::string TargetTriple = Options.TargetTriple;
    if (TargetTriple.empty())
      TargetTriple = llvm::sys::getDefaultTargetTriple();
    ArgumentStorage.push_back("-target");
    ArgumentStorage.push_back(TargetTriple);
    for (const std::string &Path : Options.IncludePaths)
      ArgumentStorage.push_back("-I" + Path);
    for (const std::string &Path : Options.SystemIncludePaths)
      ArgumentStorage.push_back("-isystem" + Path);
    ArgumentStorage.push_back("-isystem/usr/local/include");
    ArgumentStorage.push_back("-isystem/usr/include/x86_64-linux-gnu");
    ArgumentStorage.push_back("-isystem/usr/include");
    for (const std::string &Define : Options.Defines)
      ArgumentStorage.push_back("-D" + Define);
    if (!Options.Standard.empty())
      ArgumentStorage.push_back("-std=" + Options.Standard);

    auto Mix = [&](llvm::StringRef Value) {
      CacheKey ^= Value.size();
      CacheKey *= 1099511628211ull;
      for (char C : Value) {
        CacheKey ^= static_cast<unsigned char>(C);
        CacheKey *= 1099511628211ull;
      }
    };
    Mix("pllvm.importC.v3");
    Mix(pllvm::version());
    Mix(clang::getClangFullVersion());
    Mix(std::to_string(Resolved.size()));
    for (const llvm::SmallString<256> &Path : Resolved) {
      Mix(Path);
      if (auto HeaderBuffer = llvm::MemoryBuffer::getFile(Path))
        Mix((*HeaderBuffer)->getBuffer());
    }
    for (const std::string &Argument : ArgumentStorage)
      Mix(Argument);
  }

  llvm::SmallString<256> CachePath;
  llvm::SmallString<256> UmbrellaPath;
  bool RemoveUmbrella = false;
  bool UmbrellaRewritten = false;
  std::string UmbrellaSource;
  llvm::SmallString<256> ParsePath = HeaderPath;
  if (Resolved.size() > 1) {
    size_t UmbrellaSize = 0;
    for (const llvm::SmallString<256> &Path : Resolved)
      UmbrellaSize += Path.size() + 12;
    UmbrellaSource.reserve(UmbrellaSize);
    for (const llvm::SmallString<256> &Path : Resolved) {
      UmbrellaSource += "#include \"";
      llvm::SmallString<256> Slashed(Path);
      llvm::sys::path::native(Slashed, llvm::sys::path::Style::posix);
      UmbrellaSource += Slashed.str().str();
      UmbrellaSource += "\"\n";
    }
  }
  if (!Options.CacheDir.empty()) {
    CachePath = Options.CacheDir;
    llvm::sys::path::append(CachePath, "importC");
    llvm::sys::fs::create_directories(CachePath);
    llvm::sys::path::append(CachePath, llvm::utohexstr(CacheKey) + ".pch");
    if (!UmbrellaSource.empty()) {
      UmbrellaPath = CachePath;
      llvm::sys::path::replace_extension(UmbrellaPath, ".h");
      // Clang's PCH reader rejects an input file whose modification time
      // changed, so keep the generated umbrella byte- and timestamp-stable
      // across runs. Rewriting it on every run made the cache depend on how
      // long the previous compilation took.
      auto ExistingUmbrella = llvm::MemoryBuffer::getFile(UmbrellaPath);
      if (!ExistingUmbrella ||
          (*ExistingUmbrella)->getBuffer() != UmbrellaSource) {
        std::error_code Ec;
        llvm::raw_fd_ostream Stream(UmbrellaPath, Ec, llvm::sys::fs::OF_None);
        if (!Ec)
          Stream << UmbrellaSource;
        UmbrellaRewritten = true;
      }
      ParsePath = UmbrellaPath;
    }
  } else if (!UmbrellaSource.empty()) {
    int Fd = -1;
    if (!llvm::sys::fs::createTemporaryFile("pllvm-importc", "h", Fd,
                                            UmbrellaPath)) {
      llvm::raw_fd_ostream Stream(Fd, true);
      Stream << UmbrellaSource;
      RemoveUmbrella = true;
      ParsePath = UmbrellaPath;
    }
  }

  llvm::SmallString<256> DependencyPath(CachePath);
  DependencyPath += ".deps";

  bool CacheHit = false;
  std::unique_ptr<ParsedUnit> ParsedUnit;
  if (!UmbrellaRewritten && !CachePath.empty() &&
      llvm::sys::fs::exists(CachePath) &&
      llvm::sys::fs::exists(DependencyPath) &&
      dependenciesMatch(DependencyPath)) {
    ParsedUnit = std::make_unique<struct ParsedUnit>();
    auto Invocation = makeInvocation(ParsePath, true);
    if (loadCachedUnit(*ParsedUnit, CachePath, *Invocation)) {
      CacheHit = true;
      if (Options.Verbose)
        llvm::errs() << "pllvm: importC cache hit for '" << HeaderText << "'\n";
    } else {
      ParsedUnit.reset();
    }
  }
  if (!ParsedUnit) {
    ParsedUnit = parseTranslationUnit(ParsePath, "C header: ", true, false);
    if (Options.Verbose && !CachePath.empty())
      llvm::errs() << "pllvm: importC cache miss for '" << HeaderText << "'\n";
  }
  if (!ParsedUnit) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot parse C header '" + HeaderText + "'"});
    if (RemoveUmbrella)
      llvm::sys::fs::remove(UmbrellaPath);
    return;
  }

  Parsed = ParsedUnit.get();
  AST = &ParsedUnit->Unit->getASTContext();
  importCDeclarations(NameSpace, HeaderText);
  CRecordNamespace.clear();
  Parsed = nullptr;
  AST = nullptr;

  if (!CacheHit && !CachePath.empty())
    saveCachedUnit(*ParsedUnit, CachePath);
  if (!CacheHit && !CachePath.empty())
    writeDependencyFile(*ParsedUnit, DependencyPath);
  if (RemoveUmbrella)
    llvm::sys::fs::remove(UmbrellaPath);
}

} // namespace pllvm::codegen

namespace pllvm::codegen {

bool CImporter::Impl::buildCAbiSource(semir::TypeId ReturnType,
                                      llvm::ArrayRef<semir::TypeId> Params,
                                      std::string &Source, std::string &Error) {
  llvm::DenseMap<uint32_t, std::string> Names;
  std::string Declarations;
  unsigned Counter = 0;
  bool Supported = true;

  auto Fail = [&](llvm::StringRef Message) {
    if (Supported)
      Error = Message.str();
    Supported = false;
    return std::string("void");
  };
  std::function<std::string(semir::TypeId)> TypeName =
      [&](semir::TypeId Id) -> std::string {
    if (!Supported)
      return "void";
    const semir::Type &Type = Module.Types.get(Id);
    switch (Type.Kind) {
    case semir::TypeKind::Void:
      return "void";
    case semir::TypeKind::Integer:
      switch (Type.Data0) {
      case 1:
        return "_Bool";
      case 8:
        return "signed char";
      case 16:
        return "short";
      case 32:
        return "int";
      case 64:
        return "long long";
      case 128:
        return "__int128";
      default:
        return Fail("C export does not support integer width i" +
                    llvm::Twine(Type.Data0).str());
      }
    case semir::TypeKind::Float:
      switch (static_cast<semir::FloatKind>(Type.Data0)) {
      case semir::FloatKind::Float:
        return "float";
      case semir::FloatKind::Double:
        return "double";
      case semir::FloatKind::X86_FP80:
        return "long double";
      default:
        return Fail("C export does not support this floating-point type");
      }
    case semir::TypeKind::Pointer:
      return "void *";
    case semir::TypeKind::Array: {
      std::string Element = TypeName(semir::TypeId(Type.Data0));
      if (!Supported)
        return "void";
      std::string Name = "__pllvm_abi_array_" + llvm::Twine(Counter++).str();
      Declarations += "typedef " + Element + " " + Name + "[" +
                      llvm::Twine(Type.Data1).str() + "];\n";
      return Name;
    }
    case semir::TypeKind::Struct: {
      if (Type.Flags & 2)
        return Fail("C export does not support opaque structs");
      auto Existing = Names.find(Id.getRawEncoding());
      if (Existing != Names.end())
        return Existing->second;
      std::string Name = "__pllvm_abi_struct_" + llvm::Twine(Counter++).str();
      Names[Id.getRawEncoding()] = Name;
      llvm::ArrayRef<semir::TypeId> Fields =
          Module.Types.getTypeList(Type.Data0, Type.Data1);
      if (Fields.empty())
        return Fail("C export does not support empty structs");
      llvm::SmallVector<std::string, 4> FieldNames;
      for (semir::TypeId Field : Fields)
        FieldNames.push_back(TypeName(Field));
      if (!Supported)
        return "void";
      bool Packed = (Type.Flags & 1) != 0;
      if (Packed)
        Declarations += "#pragma pack(push, 1)\n";
      Declarations += "typedef struct { ";
      for (size_t I = 0; I != FieldNames.size(); ++I) {
        if (I)
          Declarations += " ";
        Declarations += FieldNames[I] + " f" + llvm::Twine(I).str() + ";";
      }
      Declarations += " } " + Name + ";\n";
      if (Packed)
        Declarations += "#pragma pack(pop)\n";
      return Name;
    }
    case semir::TypeKind::Vector:
      return Fail("C export does not support vector types");
    default:
      return Fail("C export does not support this type");
    }
  };

  semir::TypeKind ReturnKind = Module.Types.get(ReturnType).Kind;
  if (ReturnKind == semir::TypeKind::Array ||
      ReturnKind == semir::TypeKind::Vector) {
    Error = "C export does not support array or vector returns";
    return false;
  }
  std::string ReturnName = TypeName(ReturnType);
  if (!Supported) {
    Source = Declarations;
    return false;
  }
  std::string Signature = ReturnName + " __pllvm_export_abi(";
  if (Params.empty())
    Signature += "void";
  for (size_t I = 0; I != Params.size(); ++I) {
    semir::TypeKind Kind = Module.Types.get(Params[I]).Kind;
    if (Kind == semir::TypeKind::Array || Kind == semir::TypeKind::Vector) {
      Error = "C export does not support array or vector parameters";
      Source = Declarations;
      return false;
    }
    if (I)
      Signature += ", ";
    Signature += TypeName(Params[I]) + " p" + llvm::Twine(I).str();
  }
  if (!Supported) {
    Source = Declarations;
    return false;
  }
  Signature += ");\n";
  Source = Declarations + Signature;
  return true;
}

void CImporter::Impl::createCExportWrapper(
    semir::FunctionId SourceId, llvm::ArrayRef<CAbiInfo> ParameterAbi,
    CAbiInfo ReturnAbi) {
  semir::Function &Source = Module.Functions[SourceId.getRawEncoding()];
  std::string SourceName = Module.Names.get(Source.Name).str();
  std::string ExportName = Source.CExportName.isValid()
                               ? Module.Names.get(Source.CExportName).str()
                               : SourceName;
  const semir::Type SourceFunctionType = Module.Types.get(Source.Type);
  semir::TypeId LogicalReturn(SourceFunctionType.Data0);
  llvm::ArrayRef<semir::TypeId> SourceParams = Module.Types.getTypeList(
      SourceFunctionType.Data1, SourceFunctionType.Data2);
  llvm::SmallVector<semir::TypeId, 8> LogicalParams(SourceParams.begin(),
                                                    SourceParams.end());
  bool VarArg = (SourceFunctionType.Flags & 1) != 0;

  semir::TypeId SourceType = Source.Type;
  static unsigned ExportCounter = 0;
  std::string InternalName =
      "__pllvm_c_export_" + std::to_string(ExportCounter++) + "_" + SourceName;
  Source.Name = Module.Names.add(InternalName);
  Source.Link = semir::Linkage::Internal;
  Source.CExportName = Module.Names.add(ExportName);

  llvm::SmallVector<semir::TypeId, 8> AbiParams;
  AbiParams.reserve(ParameterAbi.size() + 1);
  if (ReturnAbi.SRet)
    AbiParams.push_back(Module.Types.addPointer(0));
  for (const CAbiInfo &Info : ParameterAbi) {
    if (Info.Ignored)
      continue;
    if (Info.Indirect) {
      AbiParams.push_back(Module.Types.addPointer(0));
    } else if (!Info.Aggregate) {
      AbiParams.push_back(Info.LogicalType);
    } else {
      for (const CAbiPart &Part : Info.ParamParts)
        AbiParams.push_back(Part.Type);
    }
  }
  semir::TypeId AbiReturn =
      ReturnAbi.SRet || ReturnAbi.Ignored
          ? Module.VoidType
          : (ReturnAbi.Aggregate ? ReturnAbi.AbiReturn : ReturnAbi.LogicalType);
  semir::TypeId AbiType =
      Module.Types.addFunction(AbiReturn, AbiParams, VarArg);

  semir::Function Wrapper;
  Wrapper.Name = Module.Names.add(ExportName);
  Wrapper.Type = AbiType;
  Wrapper.Link = semir::Linkage::External;
  Wrapper.IsDeclaration = false;
  Wrapper.IsExternal = true;
  semir::FunctionId WrapperId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(std::move(Wrapper));
  semir::Function &Stored = Module.Functions[WrapperId.getRawEncoding()];
  Stored.Params.reserve(AbiParams.size());
  Stored.ParamNames.reserve(AbiParams.size());
  Stored.ParamAttributes.reserve(AbiParams.size());
  for (size_t I = 0; I != AbiParams.size(); ++I) {
    semir::ValueId Value = Module.Values.add(
        semir::ValueKind::Argument, AbiParams[I], static_cast<uint32_t>(I));
    Stored.Params.push_back(Value);
    Stored.ParamNames.push_back(Module.Names.add("arg" + std::to_string(I)));
    Stored.ParamAttributes.emplace_back();
  }
  semir::BlockId BlockId =
      Module.Blocks.add(Module.Names.add("entry"), WrapperId);
  Stored.Blocks.push_back(BlockId);

  auto AddInstruction = [&](semir::Opcode Opcode, semir::TypeId Type,
                            llvm::ArrayRef<semir::ValueId> Operands,
                            uint32_t Extra0 = 0) {
    semir::InstId Inst = Module.Insts.add(Opcode, Type, Operands, NodeId());
    Module.Insts.getExtra(Inst).Extra0 = Extra0;
    Module.Blocks.addInstruction(BlockId, Inst);
    if (Type.isValid() &&
        Module.Types.get(Type).Kind != semir::TypeKind::Void) {
      semir::ValueId Value = Module.Values.add(semir::ValueKind::Instruction,
                                               Type, Inst.getRawEncoding());
      return std::make_pair(Inst, Value);
    }
    return std::make_pair(Inst, semir::ValueId());
  };
  auto IntegerConstant = [&](semir::TypeId Type, uint64_t Value) {
    semir::ConstantId Constant = Module.Constants.addInteger(
        Type, llvm::APInt(Module.Types.get(Type).Data0, Value));
    return Module.Values.add(semir::ValueKind::Constant, Type,
                             Constant.getRawEncoding());
  };
  auto MakeAlloca = [&](semir::TypeId Type, uint64_t Alignment) {
    semir::TypeId Pointer = Module.Types.addPointer(0);
    auto Result = AddInstruction(semir::Opcode::Alloca, Pointer, {},
                                 Type.getRawEncoding());
    Module.Insts.getExtra(Result.first).Alignment =
        static_cast<uint32_t>(std::max<uint64_t>(Alignment, 1));
    return Result.second;
  };
  auto MakeAggregateAlloca = [&](semir::TypeId Logical, uint64_t Alignment,
                                 uint64_t StorageSize) {
    if (StorageSize <= getTypeSize(Logical))
      return MakeAlloca(Logical, std::max<uint64_t>(Alignment, 8));
    semir::TypeId Byte = Module.Types.addInteger(8);
    semir::TypeId Storage = Module.Types.addArray(Byte, StorageSize);
    return MakeAlloca(Storage, std::max<uint64_t>(Alignment, 8));
  };
  auto Store = [&](semir::ValueId Value, semir::ValueId Pointer) {
    AddInstruction(semir::Opcode::Store, Module.VoidType, {Value, Pointer});
  };
  auto Load = [&](semir::TypeId Type, semir::ValueId Pointer) {
    return AddInstruction(semir::Opcode::Load, Type, {Pointer}).second;
  };
  semir::TypeId I8Type = Module.Types.addInteger(8);
  auto Gep = [&](semir::ValueId Pointer, uint64_t Offset) {
    semir::ValueId Index = IntegerConstant(Module.Types.addInteger(64), Offset);
    semir::TypeId PointerType = Module.Types.addPointer(0);
    return AddInstruction(semir::Opcode::GetElementPtr, PointerType,
                          {Pointer, Index}, I8Type.getRawEncoding())
        .second;
  };

  size_t AbiIndex = 0;
  auto AddAttribute = [&](size_t Index, semir::AttributeKind Kind,
                          llvm::StringRef Name, semir::TypeId Type,
                          uint64_t Value) {
    if (Index >= Stored.ParamAttributes.size())
      return;
    semir::Attribute Attribute;
    Attribute.Kind = Kind;
    Attribute.Name = Module.Names.add(Name);
    Attribute.Type = Type;
    Attribute.Value = Value;
    Stored.ParamAttributes[Index].push_back(Module.Attributes.add(Attribute));
  };
  if (ReturnAbi.SRet) {
    AddAttribute(AbiIndex, semir::AttributeKind::Type, "sret", LogicalReturn,
                 0);
    AddAttribute(AbiIndex, semir::AttributeKind::Integer, "align",
                 semir::TypeId(), ReturnAbi.Align);
    ++AbiIndex;
  }
  for (const CAbiInfo &Info : ParameterAbi) {
    if (Info.Ignored)
      continue;
    if (Info.Indirect) {
      if (Info.ByVal) {
        AddAttribute(AbiIndex, semir::AttributeKind::Type, "byval",
                     Info.LogicalType, 0);
        AddAttribute(AbiIndex, semir::AttributeKind::Integer, "align",
                     semir::TypeId(), Info.Align);
      }
      ++AbiIndex;
      continue;
    }
    if (Info.Aggregate) {
      if (Info.InReg)
        AddAttribute(AbiIndex, semir::AttributeKind::Enum, "inreg",
                     semir::TypeId(), 0);
      if (Info.AlignStack)
        AddAttribute(AbiIndex, semir::AttributeKind::Integer, "alignstack",
                     semir::TypeId(), 8);
      AbiIndex += Info.ParamParts.size();
      continue;
    }
    if (Info.InReg)
      AddAttribute(AbiIndex, semir::AttributeKind::Enum, "inreg",
                   semir::TypeId(), 0);
    if (Info.SignExt)
      AddAttribute(AbiIndex, semir::AttributeKind::Enum, "signext",
                   semir::TypeId(), 0);
    if (Info.ZeroExt)
      AddAttribute(AbiIndex, semir::AttributeKind::Enum, "zeroext",
                   semir::TypeId(), 0);
    ++AbiIndex;
  }
  if (!ReturnAbi.Aggregate && !ReturnAbi.SRet && !ReturnAbi.Ignored) {
    auto AddReturnAttribute = [&](llvm::StringRef Name) {
      semir::Attribute Attribute;
      Attribute.Kind = semir::AttributeKind::Enum;
      Attribute.Name = Module.Names.add(Name);
      Stored.ReturnAttributes.push_back(Module.Attributes.add(Attribute));
    };
    if (ReturnAbi.InReg)
      AddReturnAttribute("inreg");
    if (ReturnAbi.SignExt)
      AddReturnAttribute("signext");
    if (ReturnAbi.ZeroExt)
      AddReturnAttribute("zeroext");
  }

  llvm::SmallVector<semir::ValueId, 8> CallArguments;
  CallArguments.reserve(LogicalParams.size() + 1);
  AbiIndex = ReturnAbi.SRet ? 1 : 0;
  for (size_t I = 0; I != LogicalParams.size(); ++I) {
    const CAbiInfo &Info = ParameterAbi[I];
    if (Info.Ignored)
      continue;
    if (!Info.Aggregate) {
      CallArguments.push_back(Stored.Params[AbiIndex++]);
      continue;
    }
    if (Info.Indirect) {
      CallArguments.push_back(Load(Info.LogicalType, Stored.Params[AbiIndex]));
      ++AbiIndex;
      continue;
    }
    semir::ValueId Memory =
        MakeAggregateAlloca(Info.LogicalType, Info.Align, Info.StorageSize);
    for (const CAbiPart &Part : Info.ParamParts) {
      semir::ValueId Pointer =
          Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
      Store(Stored.Params[AbiIndex++], Pointer);
    }
    CallArguments.push_back(Load(Info.LogicalType, Memory));
  }

  semir::ValueId CalleeValue = Module.Values.add(
      semir::ValueKind::Constant, SourceType,
      Module.Constants.addFunction(SourceType, SourceId).getRawEncoding());
  llvm::SmallVector<semir::ValueId, 8> CallOperands;
  CallOperands.reserve(CallArguments.size() + 1);
  CallOperands.push_back(CalleeValue);
  CallOperands.append(CallArguments.begin(), CallArguments.end());
  auto Call = AddInstruction(semir::Opcode::Call, LogicalReturn, CallOperands);
  Module.Insts.getExtra(Call.first).Extra0 = SourceType.getRawEncoding();
  Module.Insts.getExtra(Call.first).Extra1 =
      static_cast<uint32_t>(CallArguments.size());

  auto ReturnVoid = [&]() {
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {});
  };
  if (ReturnAbi.Ignored) {
    // The C prototype returns void; the source function's value is discarded.
    ReturnVoid();
  } else if (ReturnAbi.SRet) {
    Store(Call.second, Stored.Params[0]);
    ReturnVoid();
  } else if (ReturnAbi.Aggregate) {
    if (ReturnAbi.ReturnParts.empty()) {
      ReturnVoid();
    } else {
      semir::ValueId Memory = MakeAggregateAlloca(
          ReturnAbi.LogicalType, ReturnAbi.Align, ReturnAbi.StorageSize);
      Store(Call.second, Memory);
      if (ReturnAbi.ReturnParts.size() == 1) {
        const CAbiPart &Part = ReturnAbi.ReturnParts[0];
        semir::ValueId Pointer =
            Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
        semir::ValueId Result = Load(Part.Type, Pointer);
        AddInstruction(semir::Opcode::Ret, Module.VoidType, {Result});
      } else {
        semir::ValueId Aggregate = Module.Values.add(
            semir::ValueKind::Constant, ReturnAbi.AbiReturn,
            Module.Constants
                .addSimple(semir::ConstantKind::Poison, ReturnAbi.AbiReturn)
                .getRawEncoding());
        for (size_t Index = 0; Index != ReturnAbi.ReturnParts.size(); ++Index) {
          const CAbiPart &Part = ReturnAbi.ReturnParts[Index];
          semir::ValueId Pointer =
              Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
          semir::ValueId Element = Load(Part.Type, Pointer);
          Aggregate =
              AddInstruction(semir::Opcode::InsertValue, ReturnAbi.AbiReturn,
                             {Aggregate, Element}, static_cast<uint32_t>(Index))
                  .second;
        }
        AddInstruction(semir::Opcode::Ret, Module.VoidType, {Aggregate});
      }
    }
  } else if (Module.Types.get(LogicalReturn).Kind == semir::TypeKind::Void) {
    ReturnVoid();
  } else {
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {Call.second});
  }
}

semir::FunctionId CImporter::Impl::createCAbiWrapper(
    semir::FunctionId RealFunction, semir::TypeId RealType,
    llvm::ArrayRef<semir::TypeId> LogicalParams,
    llvm::ArrayRef<CAbiInfo> ParameterAbi, CAbiInfo ReturnAbi,
    llvm::StringRef SourceName) {
  static unsigned WrapperCounter = 0;
  std::string WrapperName = "__pllvm_c_abi_" +
                            std::to_string(WrapperCounter++) + "_" +
                            SourceName.str();
  semir::Function Wrapper;
  Wrapper.Name = Module.Names.add(WrapperName);
  Wrapper.Type =
      Module.Types.addFunction(ReturnAbi.LogicalType, LogicalParams, false);
  Wrapper.Link = Hooks.exportsDeclarations() ? semir::Linkage::LinkOnceODR
                                             : semir::Linkage::Internal;
  semir::FunctionId WrapperId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(std::move(Wrapper));
  semir::Function &Stored = Module.Functions[WrapperId.getRawEncoding()];
  Stored.Params.reserve(LogicalParams.size());
  Stored.ParamNames.reserve(LogicalParams.size());
  Stored.ParamAttributes.reserve(LogicalParams.size());
  for (size_t I = 0; I != LogicalParams.size(); ++I) {
    semir::ValueId Value = Module.Values.add(
        semir::ValueKind::Argument, LogicalParams[I], static_cast<uint32_t>(I));
    Stored.Params.push_back(Value);
    Stored.ParamNames.push_back(Module.Names.add("arg" + std::to_string(I)));
    Stored.ParamAttributes.emplace_back();
  }
  semir::BlockId BlockId =
      Module.Blocks.add(Module.Names.add("entry"), WrapperId);
  Stored.Blocks.push_back(BlockId);

  auto AddInstruction = [&](semir::Opcode Opcode, semir::TypeId Type,
                            llvm::ArrayRef<semir::ValueId> Operands,
                            uint32_t Extra0 = 0) {
    semir::InstId Inst = Module.Insts.add(Opcode, Type, Operands, NodeId());
    Module.Insts.getExtra(Inst).Extra0 = Extra0;
    Module.Blocks.addInstruction(BlockId, Inst);
    if (Type.isValid() &&
        Module.Types.get(Type).Kind != semir::TypeKind::Void) {
      semir::ValueId Value = Module.Values.add(semir::ValueKind::Instruction,
                                               Type, Inst.getRawEncoding());
      return std::make_pair(Inst, Value);
    }
    return std::make_pair(Inst, semir::ValueId());
  };
  auto IntegerConstant = [&](semir::TypeId Type, uint64_t Value) {
    semir::ConstantId Constant = Module.Constants.addInteger(
        Type, llvm::APInt(Module.Types.get(Type).Data0, Value));
    return Module.Values.add(semir::ValueKind::Constant, Type,
                             Constant.getRawEncoding());
  };
  auto MakeAlloca = [&](semir::TypeId Type, uint64_t Alignment) {
    semir::TypeId Pointer = Module.Types.addPointer(0);
    auto Result = AddInstruction(semir::Opcode::Alloca, Pointer, {},
                                 Type.getRawEncoding());
    Module.Insts.getExtra(Result.first).Alignment =
        static_cast<uint32_t>(std::max<uint64_t>(Alignment, 1));
    return Result.second;
  };
  auto MakeAggregateAlloca = [&](semir::TypeId Logical, uint64_t Alignment,
                                 uint64_t StorageSize) {
    if (StorageSize <= getTypeSize(Logical))
      return MakeAlloca(Logical, std::max<uint64_t>(Alignment, 8));
    semir::TypeId Byte = Module.Types.addInteger(8);
    semir::TypeId Storage = Module.Types.addArray(Byte, StorageSize);
    return MakeAlloca(Storage, std::max<uint64_t>(Alignment, 8));
  };
  auto Store = [&](semir::ValueId Value, semir::ValueId Pointer) {
    AddInstruction(semir::Opcode::Store, Module.VoidType, {Value, Pointer});
  };
  auto Load = [&](semir::TypeId Type, semir::ValueId Pointer) {
    return AddInstruction(semir::Opcode::Load, Type, {Pointer}).second;
  };
  semir::TypeId I8 = Module.Types.addInteger(8);
  auto Gep = [&](semir::ValueId Pointer, uint64_t Offset) {
    semir::ValueId Index = IntegerConstant(Module.Types.addInteger(64), Offset);
    semir::TypeId PointerType = Module.Types.addPointer(0);
    return AddInstruction(semir::Opcode::GetElementPtr, PointerType,
                          {Pointer, Index}, I8.getRawEncoding())
        .second;
  };

  llvm::SmallVector<semir::ValueId, 8> CallArguments;
  CallArguments.reserve(LogicalParams.size() + 1);
  if (ReturnAbi.SRet)
    CallArguments.push_back(MakeAggregateAlloca(
        ReturnAbi.LogicalType, ReturnAbi.Align, ReturnAbi.StorageSize));
  for (size_t I = 0; I != LogicalParams.size(); ++I) {
    const CAbiInfo &Abi = ParameterAbi[I];
    if (Abi.Ignored)
      continue;
    if (!Abi.Aggregate) {
      CallArguments.push_back(Stored.Params[I]);
      continue;
    }
    semir::ValueId Memory =
        MakeAggregateAlloca(Abi.LogicalType, Abi.Align, Abi.StorageSize);
    Store(Stored.Params[I], Memory);
    if (Abi.Indirect) {
      CallArguments.push_back(Memory);
      continue;
    }
    for (const CAbiPart &Part : Abi.ParamParts) {
      semir::ValueId Pointer =
          Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
      CallArguments.push_back(Load(Part.Type, Pointer));
    }
  }

  semir::Function &Real = Module.Functions[RealFunction.getRawEncoding()];
  semir::ValueId CalleeValue = Module.Values.add(
      semir::ValueKind::Constant, Real.Type,
      Module.Constants.addFunction(Real.Type, RealFunction).getRawEncoding());
  llvm::SmallVector<semir::ValueId, 8> CallOperands;
  CallOperands.reserve(CallArguments.size() + 1);
  CallOperands.push_back(CalleeValue);
  CallOperands.append(CallArguments.begin(), CallArguments.end());
  semir::TypeId CallReturn =
      ReturnAbi.SRet || ReturnAbi.Ignored
          ? Module.VoidType
          : (ReturnAbi.Aggregate ? ReturnAbi.AbiReturn : ReturnAbi.LogicalType);
  auto Call = AddInstruction(semir::Opcode::Call, CallReturn, CallOperands);
  Module.Insts.getExtra(Call.first).Extra0 = RealType.getRawEncoding();
  Module.Insts.getExtra(Call.first).Extra1 =
      static_cast<uint32_t>(CallArguments.size());

  if (ReturnAbi.Ignored) {
    if (Module.Types.get(ReturnAbi.LogicalType).Kind == semir::TypeKind::Void) {
      AddInstruction(semir::Opcode::Ret, Module.VoidType, {});
    } else {
      // The C ABI discards this return value, but the wrapper's pllvm
      // signature still returns the logical type, so produce an arbitrary
      // value of it.
      semir::ValueId Undef = Module.Values.add(
          semir::ValueKind::Constant, ReturnAbi.LogicalType,
          Module.Constants
              .addSimple(semir::ConstantKind::Poison, ReturnAbi.LogicalType)
              .getRawEncoding());
      AddInstruction(semir::Opcode::Ret, Module.VoidType, {Undef});
    }
  } else if (ReturnAbi.SRet) {
    semir::ValueId Result = Load(ReturnAbi.LogicalType, CallArguments[0]);
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {Result});
  } else if (ReturnAbi.Aggregate) {
    if (ReturnAbi.ReturnParts.empty()) {
      AddInstruction(semir::Opcode::Ret, Module.VoidType, {Call.second});
    } else {
      semir::ValueId Memory = MakeAggregateAlloca(
          ReturnAbi.LogicalType, ReturnAbi.Align, ReturnAbi.StorageSize);
      if (ReturnAbi.ReturnParts.size() == 1) {
        const CAbiPart &Part = ReturnAbi.ReturnParts[0];
        semir::ValueId Pointer =
            Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
        Store(Call.second, Pointer);
      } else {
        for (size_t Index = 0; Index != ReturnAbi.ReturnParts.size(); ++Index) {
          const CAbiPart &Part = ReturnAbi.ReturnParts[Index];
          semir::ValueId Value =
              AddInstruction(semir::Opcode::ExtractValue, Part.Type,
                             {Call.second}, static_cast<uint32_t>(Index))
                  .second;
          semir::ValueId Pointer =
              Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
          Store(Value, Pointer);
        }
      }
      semir::ValueId Result = Load(ReturnAbi.LogicalType, Memory);
      AddInstruction(semir::Opcode::Ret, Module.VoidType, {Result});
    }
  } else if (Module.Types.get(ReturnAbi.LogicalType).Kind ==
             semir::TypeKind::Void) {
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {});
  } else {
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {Call.second});
  }
  Hooks.addFunction(SourceName, WrapperId);
  return WrapperId;
}

void CImporter::Impl::addABIAttributes(semir::Function &Function,
                                       const CAbiInfo &ReturnAbi,
                                       llvm::ArrayRef<CAbiInfo> ParameterAbi) {
  auto Add = [&](llvm::SmallVectorImpl<semir::AttributeId> &Attrs,
                 llvm::StringRef Name) {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Enum;
    Attribute.Name = Module.Names.add(Name);
    Attrs.push_back(Module.Attributes.add(Attribute));
  };
  const semir::Type &FunctionType = Module.Types.get(Function.Type);
  size_t NumParams =
      Module.Types.getTypeList(FunctionType.Data1, FunctionType.Data2).size();
  Function.ParamAttributes.resize(NumParams);
  size_t AbiIndex = 0;
  if (ReturnAbi.SRet) {
    semir::Attribute Sret;
    Sret.Kind = semir::AttributeKind::Type;
    Sret.Name = Module.Names.add("sret");
    Sret.Type = ReturnAbi.LogicalType;
    Function.ParamAttributes[AbiIndex].push_back(Module.Attributes.add(Sret));
    semir::Attribute Align;
    Align.Kind = semir::AttributeKind::Integer;
    Align.Name = Module.Names.add("align");
    Align.Value = ReturnAbi.Align;
    Function.ParamAttributes[AbiIndex].push_back(Module.Attributes.add(Align));
    ++AbiIndex;
  }
  for (const CAbiInfo &Info : ParameterAbi) {
    if (Info.Ignored)
      continue;
    if (Info.Indirect) {
      if (Info.ByVal) {
        semir::Attribute Byval;
        Byval.Kind = semir::AttributeKind::Type;
        Byval.Name = Module.Names.add("byval");
        Byval.Type = Info.LogicalType;
        Function.ParamAttributes[AbiIndex].push_back(
            Module.Attributes.add(Byval));
        semir::Attribute Align;
        Align.Kind = semir::AttributeKind::Integer;
        Align.Name = Module.Names.add("align");
        Align.Value = Info.Align;
        Function.ParamAttributes[AbiIndex].push_back(
            Module.Attributes.add(Align));
      }
      ++AbiIndex;
      continue;
    }
    if (Info.Aggregate) {
      if (Info.InReg)
        Add(Function.ParamAttributes[AbiIndex], "inreg");
      if (Info.AlignStack) {
        semir::Attribute Align;
        Align.Kind = semir::AttributeKind::Integer;
        Align.Name = Module.Names.add("alignstack");
        Align.Value = 8;
        Function.ParamAttributes[AbiIndex].push_back(
            Module.Attributes.add(Align));
      }
      AbiIndex += Info.ParamParts.size();
      continue;
    }
    if (Info.InReg)
      Add(Function.ParamAttributes[AbiIndex], "inreg");
    if (Info.SignExt)
      Add(Function.ParamAttributes[AbiIndex], "signext");
    if (Info.ZeroExt)
      Add(Function.ParamAttributes[AbiIndex], "zeroext");
    ++AbiIndex;
  }
  if (!ReturnAbi.Aggregate && !ReturnAbi.SRet && !ReturnAbi.Ignored) {
    if (ReturnAbi.InReg)
      Add(Function.ReturnAttributes, "inreg");
    if (ReturnAbi.SignExt)
      Add(Function.ReturnAttributes, "signext");
    if (ReturnAbi.ZeroExt)
      Add(Function.ReturnAttributes, "zeroext");
  }
}

std::pair<bool, bool> CImporter::Impl::targetExtension(semir::TypeId Type,
                                                       bool IsReturn) {
  const semir::Type &Record = Module.Types.get(Type);
  if (Record.Kind != semir::TypeKind::Integer)
    return {false, false};
  // Classify every integer width the C ABI can extend. Targets whose registers
  // are wider than the value extend 32-bit arguments and returns too (riscv64,
  // mips64, s390x, and ppc64 do), so a fixed 32-bit cutoff misses them. Widths
  // wider than 64 bits are never extended by any supported ABI, and widths C
  // cannot spell have no classification.
  switch (Record.Data0) {
  case 1:
  case 8:
  case 16:
  case 32:
  case 64:
    break;
  default:
    return {false, false};
  }
  uint64_t Key = (static_cast<uint64_t>(Type.getRawEncoding()) << 1) |
                 static_cast<uint64_t>(IsReturn);
  auto Cached = ExtensionCache.find(Key);
  if (Cached != ExtensionCache.end())
    return Cached->second;
  codegen::CAbiInfo ReturnAbi;
  llvm::SmallVector<codegen::CAbiInfo, 1> ParameterAbi;
  bool Classified = false;
  if (IsReturn) {
    Classified = classifyCAbiSignature(Type, {}, ReturnAbi, ParameterAbi);
  } else {
    Classified =
        classifyCAbiSignature(Module.VoidType, {Type}, ReturnAbi, ParameterAbi);
  }
  std::pair<bool, bool> Result{false, false};
  if (Classified) {
    const CAbiInfo &Info = IsReturn ? ReturnAbi : ParameterAbi[0];
    Result = {Info.SignExt, Info.ZeroExt};
  }
  return ExtensionCache.try_emplace(Key, Result).first->second;
}

void CImporter::Impl::addTargetExtensionAttributes(semir::Function &Function) {
  if (Function.IsDeclaration || Function.HasCExport || Function.IsImported)
    return;
  const semir::Type &FunctionType = Module.Types.get(Function.Type);
  if (FunctionType.Kind != semir::TypeKind::Function)
    return;
  auto Add = [&](llvm::SmallVectorImpl<semir::AttributeId> &Attrs,
                 std::pair<bool, bool> Extension) {
    for (semir::AttributeId Id : Attrs) {
      llvm::StringRef Name = Module.Names.get(Module.Attributes.get(Id).Name);
      if (Name == "signext" || Name == "zeroext")
        return;
    }
    llvm::StringRef Name;
    if (Extension.first)
      Name = "signext";
    else if (Extension.second)
      Name = "zeroext";
    if (Name.empty())
      return;
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Enum;
    Attribute.Name = Module.Names.add(Name);
    Attrs.push_back(Module.Attributes.add(Attribute));
  };
  Add(Function.ReturnAttributes,
      targetExtension(semir::TypeId(FunctionType.Data0), true));
  llvm::ArrayRef<semir::TypeId> Params =
      Module.Types.getTypeList(FunctionType.Data1, FunctionType.Data2);
  if (Function.ParamAttributes.size() < Params.size())
    Function.ParamAttributes.resize(Params.size());
  for (size_t I = 0; I != Params.size(); ++I)
    Add(Function.ParamAttributes[I], targetExtension(Params[I], false));
}

static bool containsX86FP80(const semir::Module &Module, semir::TypeId Type) {
  const semir::Type &Record = Module.Types.get(Type);
  switch (Record.Kind) {
  case semir::TypeKind::Float:
    return static_cast<semir::FloatKind>(Record.Data0) ==
           semir::FloatKind::X86_FP80;
  case semir::TypeKind::Array:
  case semir::TypeKind::Vector:
    return containsX86FP80(Module, semir::TypeId(Record.Data0));
  case semir::TypeKind::Struct:
    for (semir::TypeId Field :
         Module.Types.getTypeList(Record.Data0, Record.Data1))
      if (containsX86FP80(Module, Field))
        return true;
    return false;
  default:
    return false;
  }
}

bool CImporter::Impl::classifyCAbiSignature(
    semir::TypeId ReturnType, llvm::ArrayRef<semir::TypeId> Params,
    CAbiInfo &ReturnAbi, llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi) {
  bool Cacheable = !isCAbiAggregate(ReturnType);
  for (semir::TypeId Param : Params)
    Cacheable &= !isCAbiAggregate(Param);
  uint64_t CacheKey = 0;
  if (Cacheable) {
    CacheKey = scalarSignatureKey(ReturnType, Params);
    auto Cached = ScalarSignatures.find(CacheKey);
    if (Cached != ScalarSignatures.end())
      for (const ScalarSignature &Entry : Cached->second)
        if (Entry.ReturnType == ReturnType &&
            llvm::equal(Entry.Params, Params)) {
          ReturnAbi = Entry.ReturnAbi;
          ParameterAbi.assign(Entry.ParameterAbi.begin(),
                              Entry.ParameterAbi.end());
          return true;
        }
  }
  size_t TypesBefore = Module.Types.size();
  // Classification can append to the module type list, so keep a stable copy
  // when Params views that list.
  llvm::SmallVector<semir::TypeId, 8> LogicalParams(Params.begin(),
                                                    Params.end());
  std::string Source;
  std::string Error;
  if (!buildCAbiSource(ReturnType, Params, Source, Error)) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot export C ABI signature: " + Error});
    return false;
  }
  std::unique_ptr<ParsedUnit> Unit = parseExportSource(Source);
  if (!Unit) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot classify the C ABI of an exported function"});
    return false;
  }
  Parsed = Unit.get();
  AST = &Unit->Unit->getASTContext();
  // `long double` names x86_fp80 only on targets whose C long double uses the
  // x87 format. Elsewhere the header would promise a different ABI.
  bool HasX86FP80 = containsX86FP80(Module, ReturnType);
  for (semir::TypeId Param : Params)
    HasX86FP80 |= containsX86FP80(Module, Param);
  if (HasX86FP80 && &AST->getTargetInfo().getLongDoubleFormat() !=
                        &llvm::APFloat::x87DoubleExtended()) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"C export does not support x86_fp80 on a target whose "
                        "long double is not x87 extended"});
    Parsed = nullptr;
    AST = nullptr;
    return false;
  }
  clang::FunctionDecl *Function = nullptr;
  for (clang::Decl *Decl : AST->getTranslationUnitDecl()->decls()) {
    auto *Candidate = llvm::dyn_cast<clang::FunctionDecl>(Decl);
    if (Candidate && Candidate->getName() == "__pllvm_export_abi") {
      Function = Candidate;
      break;
    }
  }
  bool Supported = Function != nullptr;
  if (Supported)
    Supported = classifyFunctionAbi(Function, ReturnType, LogicalParams,
                                    ReturnAbi, ParameterAbi);
  bool CleanDiagnostics = !Unit->Diagnostics->hasErrorOccurred();
  Parsed = nullptr;
  AST = nullptr;
  if (!Supported) {
    warnFallback("exported aggregate",
                 "the target ABI has no representable lowering; leaving the "
                 "source signature unchanged");
    return false;
  }
  // Reusing the result is only safe when classification did not intern new
  // types; otherwise the anonymous aggregate types must be appended to the
  // module once per signature, as they were before.
  if (Cacheable && CleanDiagnostics && Module.Types.size() == TypesBefore) {
    ScalarSignature Entry;
    Entry.ReturnType = ReturnType;
    Entry.Params.assign(Params.begin(), Params.end());
    Entry.ReturnAbi = ReturnAbi;
    Entry.ParameterAbi.assign(ParameterAbi.begin(), ParameterAbi.end());
    ScalarSignatures[CacheKey].push_back(std::move(Entry));
  }
  return true;
}

} // namespace pllvm::codegen

namespace pllvm::codegen {

CImporter::CImporter(semir::Module &Module, CImportOptions Options,
                     CImportHooks &Hooks, DiagnosticEngine &Diagnostics)
    : Implementation(std::make_unique<Impl>(Module, std::move(Options), Hooks,
                                            Diagnostics)) {}

CImporter::~CImporter() = default;

bool CImporter::isSkippedMacro(llvm::StringRef QualifiedName) const {
  return Implementation->SkippedMacros.contains(QualifiedName);
}

void CImporter::importHeader(llvm::StringRef Header,
                             llvm::StringRef NameSpace) {
  std::string Owned = Header.str();
  Implementation->importCHeaders(Owned, NameSpace);
}

void CImporter::importHeaders(llvm::ArrayRef<std::string> Headers,
                              llvm::StringRef NameSpace) {
  Implementation->importCHeaders(Headers, NameSpace);
}

bool CImporter::isCAbiAggregate(semir::TypeId Type) const {
  return Implementation->isCAbiAggregate(Type);
}

bool CImporter::classifyCAbiSignature(
    semir::TypeId ReturnType, llvm::ArrayRef<semir::TypeId> Params,
    CAbiInfo &ReturnAbi, llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi) {
  return Implementation->classifyCAbiSignature(ReturnType, Params, ReturnAbi,
                                               ParameterAbi);
}

void CImporter::createCExportWrapper(semir::FunctionId SourceFunction,
                                     llvm::ArrayRef<CAbiInfo> ParameterAbi,
                                     CAbiInfo ReturnAbi) {
  Implementation->createCExportWrapper(SourceFunction, ParameterAbi, ReturnAbi);
}

void CImporter::addCAbiAttributes(semir::Function &Function,
                                  const CAbiInfo &ReturnAbi,
                                  llvm::ArrayRef<CAbiInfo> ParameterAbi) {
  Implementation->addABIAttributes(Function, ReturnAbi, ParameterAbi);
}

void CImporter::addTargetExtensionAttributes(semir::Function &Function) {
  Implementation->addTargetExtensionAttributes(Function);
}

bool CImporter::queryLayouts(llvm::StringRef Source, CImportLayouts &Layouts) {
  return Implementation->collectLayouts(Source, Layouts);
}

uint64_t CImporter::headerSetFingerprint(const CImportOptions &Options,
                                         llvm::ArrayRef<std::string> Headers) {
  if (Headers.empty())
    return 0;
  llvm::SmallVector<llvm::StringRef, 16> Directories;
  collectHeaderDirectories(Options, Directories);
  llvm::SmallVector<llvm::SmallString<256>, 0> Resolved;
  Resolved.reserve(Headers.size());
  for (const std::string &Header : Headers)
    Resolved.push_back(resolveHeaderPath(Directories, Header));

  llvm::SmallString<256> UmbrellaPath;
  std::string UmbrellaSource;
  size_t UmbrellaSize = 0;
  for (const llvm::SmallString<256> &Path : Resolved)
    UmbrellaSize += Path.size() + 12;
  UmbrellaSource.reserve(UmbrellaSize);
  for (const llvm::SmallString<256> &Path : Resolved) {
    UmbrellaSource += "#include \"";
    llvm::SmallString<256> Slashed(Path);
    llvm::sys::path::native(Slashed, llvm::sys::path::Style::posix);
    UmbrellaSource += Slashed.str().str();
    UmbrellaSource += "\"\n";
  }
  int Fd = -1;
  if (llvm::sys::fs::createTemporaryFile("pllvm-importc-fp", "h", Fd,
                                         UmbrellaPath))
    return 0;
  {
    llvm::raw_fd_ostream Stream(Fd, true);
    Stream << UmbrellaSource;
  }

  semir::Module Module;
  NullCImportHooks Hooks;
  SourceManager SourceManagerRef;
  DiagnosticEngine Diagnostics(SourceManagerRef);
  Impl Compiler(Module, Options, Hooks, Diagnostics);
  std::unique_ptr<ParsedUnit> Unit =
      Compiler.parseTranslationUnit(UmbrellaPath, "", true, false);
  if (!Unit) {
    llvm::sys::fs::remove(UmbrellaPath);
    return 0;
  }
  uint64_t Hash = 1469598103934665603ull;
  auto Mix = [&](llvm::StringRef Value) {
    Hash ^= Value.size();
    Hash *= 1099511628211ull;
    for (char C : Value) {
      Hash ^= static_cast<unsigned char>(C);
      Hash *= 1099511628211ull;
    }
  };
  clang::SourceManager &SourceManager = Unit->Unit->getSourceManager();
  llvm::StringRef MainFile;
  if (auto Main =
          SourceManager.getFileEntryRefForID(SourceManager.getMainFileID()))
    MainFile = Main->getName();
  for (const auto &Dependency : Compiler.collectDependencies(*Unit)) {
    // The umbrella that names the header set is a transient file with a
    // random name. The headers it includes are hashed through their own
    // entries, so hashing the umbrella would make the fingerprint unstable.
    if (Dependency.first == MainFile)
      continue;
    Mix(Dependency.first);
    Mix(llvm::utohexstr(Dependency.second));
  }
  Mix(pllvm::version());
  Mix(clang::getClangFullVersion());
  Mix(Options.TargetTriple);
  for (const std::string &Path : Options.IncludePaths)
    Mix(Path);
  for (const std::string &Path : Options.SystemIncludePaths)
    Mix(Path);
  for (const std::string &Define : Options.Defines)
    Mix(Define);
  Mix(Options.Standard);
  llvm::sys::fs::remove(UmbrellaPath);
  return Hash;
}

} // namespace pllvm::codegen
