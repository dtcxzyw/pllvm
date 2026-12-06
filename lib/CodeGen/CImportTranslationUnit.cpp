// SPDX-License-Identifier: Apache-2.0
#include "CImportInternal.h"

#include "pllvm/CodeGen/CodeGen.h"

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
#include "clang/CodeGen/ModuleBuilder.h"
#include "clang/Driver/Compilation.h"
#include "clang/Driver/Driver.h"
#include "clang/Driver/Job.h"
#include "clang/Frontend/ASTUnit.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Frontend/FrontendOptions.h"
#include "clang/Lex/HeaderSearchOptions.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "clang/Serialization/PCHContainerOperations.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#if defined(__unix__) || defined(__APPLE__)
#include <csetjmp>
#include <csignal>
#include <pthread.h>
#if defined(__APPLE__)
// Darwin's <ucontext.h> only exposes the type when _XOPEN_SOURCE is set
// because the context-switching functions are deprecated. The non-deprecated
// <sys/ucontext.h> provides the type without those declarations.
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#endif

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace pllvm::codegen {

ImportDiagnosticConsumer::ImportDiagnosticConsumer(
    DiagnosticEngine &Diagnostics, llvm::StringRef Prefix, bool ReportErrors)
    : Diagnostics(Diagnostics), Prefix(Prefix.str()),
      ReportErrors(ReportErrors) {}

void ImportDiagnosticConsumer::HandleDiagnostic(
    clang::DiagnosticsEngine::Level Level, const clang::Diagnostic &Info) {
  if (Level < clang::DiagnosticsEngine::Error)
    return;
  if (!ReportErrors)
    return;
  llvm::SmallString<256> Message;
  Info.FormatDiagnostic(Message);
  Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                     {Prefix + Message.str().str()});
}

std::shared_ptr<clang::CompilerInvocation>
CImporter::Impl::makeInvocation(llvm::StringRef Path, bool DetailedRecord) {
  // Ask the clang driver for the target configuration. Rebuilding the
  // invocation by hand duplicated driver logic (target flags, Microsoft
  // extensions, system header search) and missed target defaults such as the
  // predefined macros that the Windows SDK expects.
  llvm::SmallString<256> ClangPath(PLLVM_CLANG_PATH);
  std::string Clang = ClangPath.str().str();
  if (Clang.empty()) {
    if (auto Found = llvm::sys::findProgramByName("clang"))
      Clang = *Found;
  }
  if (!Clang.empty()) {
    llvm::SmallString<256> ClangBin(llvm::sys::path::parent_path(Clang));
    llvm::SmallString<256> ClangPrefix(llvm::sys::path::parent_path(ClangBin));
    llvm::SmallString<256> ResourceDir(ClangPrefix);
    llvm::sys::path::append(ResourceDir, "lib", "clang",
                            CLANG_VERSION_MAJOR_STRING, "include");

    std::vector<std::string> DriverArgs;
    DriverArgs.push_back(Clang);
    DriverArgs.push_back("-fsyntax-only");
    DriverArgs.push_back("-x");
    DriverArgs.push_back("c");
    std::string ImportTriple = TargetTriple.str();
    if (!Options.DeploymentTarget.empty())
      ImportTriple =
          withDeploymentTarget(ImportTriple, Options.DeploymentTarget);
    DriverArgs.push_back("-target");
    DriverArgs.push_back(ImportTriple);
    DriverArgs.push_back("-resource-dir");
    DriverArgs.push_back(ResourceDir.str().str());
    if (!Options.Standard.empty())
      DriverArgs.push_back("-std=" + Options.Standard);
    if (!Options.SourceDirectory.empty()) {
      DriverArgs.push_back("-iquote");
      DriverArgs.push_back(Options.SourceDirectory);
    }
    for (const std::string &Include : Options.IncludePaths) {
      DriverArgs.push_back("-I");
      DriverArgs.push_back(Include);
    }
    for (const std::string &Include : Options.SystemIncludePaths) {
      DriverArgs.push_back("-isystem");
      DriverArgs.push_back(Include);
    }
    for (const std::string &Define : Options.Defines)
      DriverArgs.push_back("-D" + Define);
    DriverArgs.push_back(Path.str());

    std::vector<const char *> DriverArgv;
    DriverArgv.reserve(DriverArgs.size());
    for (const std::string &Argument : DriverArgs)
      DriverArgv.push_back(Argument.c_str());

    auto DiagOpts = std::make_shared<clang::DiagnosticOptions>();
    clang::DiagnosticsEngine Diags(new clang::DiagnosticIDs(), *DiagOpts,
                                   new clang::IgnoringDiagConsumer(), true);
    clang::driver::Driver Driver(Clang, ImportTriple, Diags);
    Driver.setCheckInputsExist(false);
    std::unique_ptr<clang::driver::Compilation> Compilation(
        Driver.BuildCompilation(DriverArgv));
    if (Compilation && !Diags.hasErrorOccurred()) {
      for (const clang::driver::Command &Job : Compilation->getJobs()) {
        llvm::ArrayRef<const char *> JobArgs = Job.getArguments();
        if (!JobArgs.empty() && llvm::StringRef(JobArgs.front()) == "-cc1")
          JobArgs = JobArgs.drop_front();
        if (JobArgs.empty() || llvm::StringRef(JobArgs.front()) != "-triple")
          continue;
        auto Invocation = std::make_shared<clang::CompilerInvocation>();
        if (!clang::CompilerInvocation::CreateFromArgs(*Invocation, JobArgs,
                                                       Diags))
          continue;
        Invocation->getPreprocessorOpts().DetailedRecord = DetailedRecord;
#if LLVM_VERSION_MAJOR >= 24
        Invocation->getCodeGenOpts().setSmallIntABICompat(
            clang::CodeGenOptions::SmallIntABICompatKind::Platform);
#endif
        return Invocation;
      }
    }
  }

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
  llvm::SmallString<256> FallbackClangPath(PLLVM_CLANG_PATH);
  llvm::SmallString<256> FallbackClangBin(
      llvm::sys::path::parent_path(FallbackClangPath));
  llvm::SmallString<256> FallbackClangPrefix(
      llvm::sys::path::parent_path(FallbackClangBin));
  llvm::SmallString<256> FallbackResourceDir(FallbackClangPrefix);
  llvm::sys::path::append(FallbackResourceDir, "lib", "clang",
                          CLANG_VERSION_MAJOR_STRING, "include");
  HeaderSearch.ResourceDir = FallbackResourceDir.str();
  HeaderSearch.AddPath(FallbackResourceDir, clang::frontend::System, false,
                       false);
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

#if LLVM_VERSION_MAJOR >= 24
  Invocation->getCodeGenOpts().setSmallIntABICompat(
      clang::CodeGenOptions::SmallIntABICompatKind::Platform);
#endif
  auto &PreprocessorOpts = Invocation->getPreprocessorOpts();
  PreprocessorOpts.DetailedRecord = DetailedRecord;
  for (const std::string &Define : Options.Defines)
    PreprocessorOpts.addMacroDef(Define);
  return Invocation;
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
                                      bool DetailedRecord) {
  auto Result = std::make_unique<ParsedUnit>();
  auto DiagOpts = std::make_shared<clang::DiagnosticOptions>();
  Result->Diagnostics = new clang::DiagnosticsEngine(
      new clang::DiagnosticIDs(), *DiagOpts,
      new ImportDiagnosticConsumer(Diagnostics, DiagnosticPrefix), true);
  Result->PCHContainerOps = std::make_shared<clang::PCHContainerOperations>();
  // A header named relative to the header search path is not a file the driver
  // can open as the main input. Parse a small wrapper that includes it so the
  // regular include search resolves system headers such as windows.h.
  struct TemporaryInput {
    llvm::SmallString<256> Path;
    bool Active = false;
    ~TemporaryInput() {
      if (Active)
        llvm::sys::fs::remove(Path);
    }
  } TemporaryInputFile;
  llvm::StringRef InputPath = Path;
  if (!llvm::sys::fs::exists(Path) && !Path.contains('"') &&
      !Path.contains('\n')) {
    int Fd = -1;
    if (std::error_code Error = llvm::sys::fs::createTemporaryFile(
            "pllvm-import", "c", Fd, TemporaryInputFile.Path))
      return nullptr;
    {
      llvm::raw_fd_ostream Stream(Fd, true);
      Stream << "#include \"" << Path << "\"\n";
    }
    TemporaryInputFile.Active = true;
    InputPath = TemporaryInputFile.Path;
  }
  Result->Invocation = makeInvocation(InputPath, DetailedRecord);
  auto Invocation = Result->Invocation;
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
  auto Result = parseTranslationUnit(Path, DiagnosticPrefix, false);
  llvm::sys::fs::remove(Path);
  return Result;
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

} // namespace pllvm::codegen
