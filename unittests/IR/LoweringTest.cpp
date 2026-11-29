// SPDX-License-Identifier: Apache-2.0
#include "pllvm/IR/IR.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Sema/Sema.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "llvm/IR/Instructions.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace pllvm;

namespace {

struct LowerResult {
  SourceManager Source;
  DiagnosticEngine Diagnostics;
  FileID File;
  ParsedFile Parsed;
  std::optional<semir::Module> Sem;
  std::unique_ptr<llvm::LLVMContext> Context;
  std::unique_ptr<llvm::Module> Module;
  std::string Error;

  explicit LowerResult(llvm::StringRef Text)
      : Diagnostics(Source), File(Source.addBuffer("test.pll", Text)),
        Parsed(Parser::parse(Source, File, Diagnostics)) {
    Sema Sema(Source, Parsed, Diagnostics, SemaOptions());
    auto Result = Sema.run();
    if (!Result) {
      llvm::consumeError(Result.takeError());
      return;
    }
    Sem = std::move(*Result);
    Context = std::make_unique<llvm::LLVMContext>();
    LoweringOptions Options;
    Options.TargetTriple = "x86_64-unknown-linux-gnu";
    auto ModuleResult = lowerToLLVM(*Sem, *Context, Options);
    if (ModuleResult)
      Module = std::move(*ModuleResult);
    else
      Error = llvm::toString(ModuleResult.takeError());
  }
};

} // namespace

TEST(Lowering, SimpleFunction) {
  LowerResult Result(R"(define i32 @add(i32 %a, i32 %b) {
entry:
  %sum = add i32 %a, %b
  ret i32 %sum
}
)");
  if (!Result.Module) {
    Result.Diagnostics.print(llvm::errs());
    FAIL() << "lowering failed: " << Result.Error;
  }
  EXPECT_FALSE(llvm::verifyModule(*Result.Module, &llvm::errs()));
  llvm::Function *Add = Result.Module->getFunction("add");
  ASSERT_NE(Add, nullptr);
  EXPECT_EQ(Add->arg_size(), 2u);
  ASSERT_EQ(Add->size(), 1u);
  EXPECT_EQ(Add->front().size(), 2u);
  std::string Text;
  llvm::raw_string_ostream Stream(Text);
  Result.Module->print(Stream, nullptr);
  EXPECT_NE(Text.find("define i32 @add(i32 %a, i32 %b)"), std::string::npos);
  EXPECT_NE(Text.find("add i32"), std::string::npos);
}

TEST(Lowering, GlobalsAndControlFlow) {
  LowerResult Result(R"(@g = global i32 7
define i32 @abs(i32 %x) {
entry:
  %neg = icmp slt i32 %x, 0
  br i1 %neg, label %then, label %else
then:
  %sub = sub i32 0, %x
  br label %join
else:
  br label %join
join:
  %r = phi i32 [ %sub, %then ], [ %x, %else ]
  ret i32 %r
}
)");
  if (!Result.Module) {
    Result.Diagnostics.print(llvm::errs());
    FAIL() << "lowering failed: " << Result.Error;
  }
  EXPECT_FALSE(llvm::verifyModule(*Result.Module, &llvm::errs()));
  EXPECT_NE(Result.Module->getGlobalVariable("g"), nullptr);
  llvm::Function *Fn = Result.Module->getFunction("abs");
  ASSERT_NE(Fn, nullptr);
  EXPECT_EQ(Fn->size(), 4u);
}

TEST(Lowering, AggregateConstants) {
  LowerResult Result(R"(%S = type { i32, i8 }
@a = global [2 x i32] [i32 1, i32 2]
@b = global %S { i32 3, i8 4 }
@str = global [6 x i8] c"hello\00"
)");
  if (!Result.Module) {
    Result.Diagnostics.print(llvm::errs());
    FAIL() << "lowering failed: " << Result.Error;
  }
  EXPECT_FALSE(llvm::verifyModule(*Result.Module, &llvm::errs()));
  ASSERT_NE(Result.Module->getGlobalVariable("a"), nullptr);
  ASSERT_NE(Result.Module->getGlobalVariable("b"), nullptr);
  ASSERT_NE(Result.Module->getGlobalVariable("str"), nullptr);
}

TEST(Lowering, DeterministicModuleOutput) {
  const char *Source = R"(@g = global i32 7
define i32 @f(i32 %x) {
entry:
  %a = add i32 %x, 1
  %b = icmp sgt i32 %a, 0
  br i1 %b, label %yes, label %no
yes:
  ret i32 %a
no:
  ret i32 0
}
)";
  LowerResult First(Source);
  LowerResult Second(Source);
  ASSERT_TRUE(First.Module != nullptr) << First.Error;
  ASSERT_TRUE(Second.Module != nullptr) << Second.Error;
  std::string FirstText;
  std::string SecondText;
  llvm::raw_string_ostream FirstStream(FirstText);
  llvm::raw_string_ostream SecondStream(SecondText);
  First.Module->print(FirstStream, nullptr);
  Second.Module->print(SecondStream, nullptr);
  FirstStream.flush();
  SecondStream.flush();
  EXPECT_EQ(FirstText, SecondText);
  EXPECT_EQ(First.Module->getModuleIdentifier(),
            Second.Module->getModuleIdentifier());
  EXPECT_EQ(First.Module->getTargetTriple(), Second.Module->getTargetTriple());
}

TEST(Lowering, PreservesInstructionAndModuleProperties) {
  LowerResult Result(R"(declare float @gf(float)
declare i32 @g(i32) addrspace(1)
@gtls = thread_local(initialexec) global i32 0
@gexp = dllexport global i32 0, partition "part.g"
@atls = thread_local(initialexec) alias i32, ptr @gtls
@aexp = dllexport alias i32, ptr @gexp, partition "part.a"
define dllexport void @dll() partition "part.f" addrspace(1) {
entry:
  ret void
}
define i32 @f(i32 %x, i64 %wide) {
entry:
  %tail = tail call i32 @g(i32 %x)
  %fast = call fast float @gf(float 1.000000e+00)
  %ia = alloca inalloca i32
  %sr = alloca swifterror ptr
  store ptr null, ptr %sr
  %tr = trunc nuw nsw i64 %wide to i32
  ret i32 %tail
}
)");
  if (!Result.Module) {
    Result.Diagnostics.print(llvm::errs());
    FAIL() << "lowering failed: " << Result.Error;
  }
  EXPECT_FALSE(llvm::verifyModule(*Result.Module, &llvm::errs()));
  llvm::Function *F = Result.Module->getFunction("f");
  ASSERT_NE(F, nullptr);
  llvm::CallInst *Tail = nullptr;
  llvm::CallInst *Fast = nullptr;
  llvm::AllocaInst *Inalloca = nullptr;
  llvm::AllocaInst *Swifterror = nullptr;
  llvm::TruncInst *Trunc = nullptr;
  for (llvm::Instruction &Inst : F->getEntryBlock()) {
    if (auto *Call = llvm::dyn_cast<llvm::CallInst>(&Inst)) {
      if (Call->getCalledFunction() &&
          Call->getCalledFunction()->getName() == "g")
        Tail = Call;
      if (Call->getCalledFunction() &&
          Call->getCalledFunction()->getName() == "gf")
        Fast = Call;
    }
    if (auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(&Inst)) {
      if (Alloca->isUsedWithInAlloca())
        Inalloca = Alloca;
      if (Alloca->isSwiftError())
        Swifterror = Alloca;
    }
    if (auto *Cast = llvm::dyn_cast<llvm::TruncInst>(&Inst))
      Trunc = Cast;
  }
  ASSERT_NE(Tail, nullptr);
  EXPECT_EQ(Tail->getTailCallKind(), llvm::CallInst::TCK_Tail);
  ASSERT_NE(Fast, nullptr);
  EXPECT_TRUE(Fast->getFastMathFlags().allowReassoc());
  EXPECT_TRUE(Fast->getFastMathFlags().noNaNs());
  ASSERT_NE(Inalloca, nullptr);
  ASSERT_NE(Swifterror, nullptr);
  ASSERT_NE(Trunc, nullptr);
  EXPECT_TRUE(Trunc->hasNoUnsignedWrap());
  EXPECT_TRUE(Trunc->hasNoSignedWrap());
  llvm::Function *Dll = Result.Module->getFunction("dll");
  ASSERT_NE(Dll, nullptr);
  EXPECT_EQ(Dll->getAddressSpace(), 1u);
  EXPECT_EQ(Dll->getPartition(), "part.f");
  EXPECT_EQ(Dll->getDLLStorageClass(),
            llvm::GlobalValue::DLLExportStorageClass);
  llvm::GlobalVariable *Gexp = Result.Module->getGlobalVariable("gexp");
  ASSERT_NE(Gexp, nullptr);
  EXPECT_EQ(Gexp->getPartition(), "part.g");
  EXPECT_EQ(Gexp->getDLLStorageClass(),
            llvm::GlobalValue::DLLExportStorageClass);
  llvm::GlobalAlias *Atls = Result.Module->getNamedAlias("atls");
  ASSERT_NE(Atls, nullptr);
  EXPECT_EQ(Atls->getThreadLocalMode(), llvm::GlobalValue::InitialExecTLSModel);
  llvm::GlobalAlias *Aexp = Result.Module->getNamedAlias("aexp");
  ASSERT_NE(Aexp, nullptr);
  EXPECT_EQ(Aexp->getPartition(), "part.a");
  EXPECT_EQ(Aexp->getDLLStorageClass(),
            llvm::GlobalValue::DLLExportStorageClass);
}

TEST(Lowering, MalformedTypeRecordReportsError) {
  // A corrupt or user-supplied interface can contain a type record whose
  // type-list range points outside the store. Lowering must report an error
  // instead of slicing the list out of range.
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer("test.pll", R"(%S = type { i32 }
define void @f() {
entry:
  ret void
}
)");
  ParsedFile Parsed = Parser::parse(Source, File, Diagnostics);
  Sema Sema(Source, Parsed, Diagnostics, SemaOptions());
  auto SemResult = Sema.run();
  ASSERT_TRUE(bool(SemResult));
  semir::Module Module = std::move(*SemResult);

  semir::TypeId StructId;
  for (size_t I = 0; I != Module.Types.size(); ++I) {
    auto Id = semir::TypeId(static_cast<uint32_t>(I));
    if (Module.Types.get(Id).Kind == semir::TypeKind::Struct) {
      StructId = Id;
      break;
    }
  }
  ASSERT_TRUE(StructId.isValid());
  semir::Type &Record = Module.Types.get(StructId);
  Record.Data0 = static_cast<uint32_t>(Module.Types.typeListSize() + 1);
  Record.Data1 = 1;

  llvm::LLVMContext Context;
  LoweringOptions Options;
  Options.TargetTriple = "x86_64-unknown-linux-gnu";
  auto Lowered = lowerToLLVM(Module, Context, Options);
  ASSERT_FALSE(bool(Lowered));
  std::string Error = llvm::toString(Lowered.takeError());
  EXPECT_NE(Error.find("malformed type record"), std::string::npos) << Error;
  EXPECT_NE(Error.find("out of range"), std::string::npos) << Error;
}
