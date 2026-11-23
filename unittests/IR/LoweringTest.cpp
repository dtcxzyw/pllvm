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
  SourceManager source;
  DiagnosticEngine diagnostics;
  FileID file;
  ParsedFile parsed;
  std::optional<semir::Module> sem;
  std::unique_ptr<llvm::LLVMContext> context;
  std::unique_ptr<llvm::Module> module;
  std::string error;

  explicit LowerResult(llvm::StringRef text)
      : diagnostics(source), file(source.addBuffer("test.pll", text)),
        parsed(Parser::parse(source, file, diagnostics)) {
    Sema sema(source, parsed, diagnostics, SemaOptions());
    auto result = sema.run();
    if (!result) {
      llvm::consumeError(result.takeError());
      return;
    }
    sem = std::move(*result);
    context = std::make_unique<llvm::LLVMContext>();
    LoweringOptions options;
    options.TargetTriple = "x86_64-unknown-linux-gnu";
    auto moduleResult = lowerToLLVM(*sem, *context, options);
    if (moduleResult)
      module = std::move(*moduleResult);
    else
      error = llvm::toString(moduleResult.takeError());
  }
};

} // namespace

TEST(Lowering, SimpleFunction) {
  LowerResult result(R"(define i32 @add(i32 %a, i32 %b) {
entry:
  %sum = add i32 %a, %b
  ret i32 %sum
}
)");
  if (!result.module) {
    result.diagnostics.print(llvm::errs());
    FAIL() << "lowering failed: " << result.error;
  }
  EXPECT_FALSE(llvm::verifyModule(*result.module, &llvm::errs()));
  llvm::Function *add = result.module->getFunction("add");
  ASSERT_NE(add, nullptr);
  EXPECT_EQ(add->arg_size(), 2u);
  ASSERT_EQ(add->size(), 1u);
  EXPECT_EQ(add->front().size(), 2u);
  std::string text;
  llvm::raw_string_ostream stream(text);
  result.module->print(stream, nullptr);
  EXPECT_NE(text.find("define i32 @add(i32 %a, i32 %b)"), std::string::npos);
  EXPECT_NE(text.find("add i32"), std::string::npos);
}

TEST(Lowering, GlobalsAndControlFlow) {
  LowerResult result(R"(@g = global i32 7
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
  if (!result.module) {
    result.diagnostics.print(llvm::errs());
    FAIL() << "lowering failed: " << result.error;
  }
  EXPECT_FALSE(llvm::verifyModule(*result.module, &llvm::errs()));
  EXPECT_NE(result.module->getGlobalVariable("g"), nullptr);
  llvm::Function *fn = result.module->getFunction("abs");
  ASSERT_NE(fn, nullptr);
  EXPECT_EQ(fn->size(), 4u);
}

TEST(Lowering, AggregateConstants) {
  LowerResult result(R"(%S = type { i32, i8 }
@a = global [2 x i32] [i32 1, i32 2]
@b = global %S { i32 3, i8 4 }
@str = global [6 x i8] c"hello\00"
)");
  if (!result.module) {
    result.diagnostics.print(llvm::errs());
    FAIL() << "lowering failed: " << result.error;
  }
  EXPECT_FALSE(llvm::verifyModule(*result.module, &llvm::errs()));
  ASSERT_NE(result.module->getGlobalVariable("a"), nullptr);
  ASSERT_NE(result.module->getGlobalVariable("b"), nullptr);
  ASSERT_NE(result.module->getGlobalVariable("str"), nullptr);
}

TEST(Lowering, DeterministicModuleOutput) {
  const char *source = R"(@g = global i32 7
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
  LowerResult first(source);
  LowerResult second(source);
  ASSERT_TRUE(first.module != nullptr) << first.error;
  ASSERT_TRUE(second.module != nullptr) << second.error;
  std::string firstText;
  std::string secondText;
  llvm::raw_string_ostream firstStream(firstText);
  llvm::raw_string_ostream secondStream(secondText);
  first.module->print(firstStream, nullptr);
  second.module->print(secondStream, nullptr);
  firstStream.flush();
  secondStream.flush();
  EXPECT_EQ(firstText, secondText);
  EXPECT_EQ(first.module->getModuleIdentifier(),
            second.module->getModuleIdentifier());
  EXPECT_EQ(first.module->getTargetTriple(), second.module->getTargetTriple());
}

TEST(Lowering, PreservesInstructionAndModuleProperties) {
  LowerResult result(R"(declare float @gf(float)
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
  if (!result.module) {
    result.diagnostics.print(llvm::errs());
    FAIL() << "lowering failed: " << result.error;
  }
  EXPECT_FALSE(llvm::verifyModule(*result.module, &llvm::errs()));
  llvm::Function *f = result.module->getFunction("f");
  ASSERT_NE(f, nullptr);
  llvm::CallInst *tail = nullptr;
  llvm::CallInst *fast = nullptr;
  llvm::AllocaInst *inalloca = nullptr;
  llvm::AllocaInst *swifterror = nullptr;
  llvm::TruncInst *trunc = nullptr;
  for (llvm::Instruction &inst : f->getEntryBlock()) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      if (call->getCalledFunction() &&
          call->getCalledFunction()->getName() == "g")
        tail = call;
      if (call->getCalledFunction() &&
          call->getCalledFunction()->getName() == "gf")
        fast = call;
    }
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst)) {
      if (alloca->isUsedWithInAlloca())
        inalloca = alloca;
      if (alloca->isSwiftError())
        swifterror = alloca;
    }
    if (auto *cast = llvm::dyn_cast<llvm::TruncInst>(&inst))
      trunc = cast;
  }
  ASSERT_NE(tail, nullptr);
  EXPECT_EQ(tail->getTailCallKind(), llvm::CallInst::TCK_Tail);
  ASSERT_NE(fast, nullptr);
  EXPECT_TRUE(fast->getFastMathFlags().allowReassoc());
  EXPECT_TRUE(fast->getFastMathFlags().noNaNs());
  ASSERT_NE(inalloca, nullptr);
  ASSERT_NE(swifterror, nullptr);
  ASSERT_NE(trunc, nullptr);
  EXPECT_TRUE(trunc->hasNoUnsignedWrap());
  EXPECT_TRUE(trunc->hasNoSignedWrap());
  llvm::Function *dll = result.module->getFunction("dll");
  ASSERT_NE(dll, nullptr);
  EXPECT_EQ(dll->getAddressSpace(), 1u);
  EXPECT_EQ(dll->getPartition(), "part.f");
  EXPECT_EQ(dll->getDLLStorageClass(),
            llvm::GlobalValue::DLLExportStorageClass);
  llvm::GlobalVariable *gexp = result.module->getGlobalVariable("gexp");
  ASSERT_NE(gexp, nullptr);
  EXPECT_EQ(gexp->getPartition(), "part.g");
  EXPECT_EQ(gexp->getDLLStorageClass(),
            llvm::GlobalValue::DLLExportStorageClass);
  llvm::GlobalAlias *atls = result.module->getNamedAlias("atls");
  ASSERT_NE(atls, nullptr);
  EXPECT_EQ(atls->getThreadLocalMode(), llvm::GlobalValue::InitialExecTLSModel);
  llvm::GlobalAlias *aexp = result.module->getNamedAlias("aexp");
  ASSERT_NE(aexp, nullptr);
  EXPECT_EQ(aexp->getPartition(), "part.a");
  EXPECT_EQ(aexp->getDLLStorageClass(),
            llvm::GlobalValue::DLLExportStorageClass);
}
