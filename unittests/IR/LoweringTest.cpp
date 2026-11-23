// SPDX-License-Identifier: Apache-2.0
#include "pllvm/IR/IR.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Sema/Sema.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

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
