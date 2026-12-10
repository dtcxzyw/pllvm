// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Ubi/Ubi.h"

#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

#include <memory>
#include <string>
#include <vector>

using namespace pllvm::ubi;

static std::unique_ptr<llvm::Module> parse(llvm::LLVMContext &Ctx,
                                           llvm::StringRef Source) {
  llvm::SMDiagnostic Err;
  auto M = llvm::parseAssemblyString(Source, Err, Ctx);
  if (!M)
    Err.print("UbiTest", llvm::errs());
  return M;
}

TEST(Ubi, RunsMainWithArgumentsAndClock) {
  llvm::LLVMContext Ctx;
  auto M = parse(Ctx, R"(
    %timespec = type { i64, i64 }
    @fmt = private constant [17 x i8] c"argc=%d time=%d\0A\00"
    @ts = global %timespec zeroinitializer, align 8
    declare i32 @printf(ptr, ...)
    declare i32 @clock_gettime(i32, ptr)
    define i32 @main(i32 %argc, ptr %argv) {
    entry:
      %c = call i32 @clock_gettime(i32 0, ptr @ts)
      %p = getelementptr %timespec, ptr @ts, i64 0, i32 1
      %ns = load i64, ptr %p, align 8
      %n = trunc i64 %ns to i32
      %r = call i32 (ptr, ...) @printf(ptr @fmt, i32 %argc, i32 %n)
      ret i32 7
    }
  )");
  ASSERT_TRUE(M);

  std::string Out;
  llvm::raw_string_ostream OS(Out);
  std::string Err;
  llvm::raw_string_ostream ES(Err);
  DeterministicHostEnvironment Env;
  Options Opts;
  Opts.Deterministic = true;
  std::vector<std::string> Args = {"prog", "one", "two"};

  auto Result = runModule(*M, Args, Opts, Env, OS, ES);
  ASSERT_TRUE(static_cast<bool>(Result)) << llvm::toString(Result.takeError());
  EXPECT_EQ(Result->ExitCode, 7);
  EXPECT_EQ(Result->Exit.Kind,
            llvm::ubi::ProgramExitInfo::ProgramExitKind::Returned);
  EXPECT_EQ(Out, "argc=3 time=0\n");
  EXPECT_TRUE(Err.empty());
}

TEST(Ubi, RejectsUnknownEntry) {
  llvm::LLVMContext Ctx;
  auto M = parse(Ctx, "define i32 @main() { ret i32 0 }");
  ASSERT_TRUE(M);

  std::string Out;
  std::string Err;
  llvm::raw_string_ostream OS(Out);
  llvm::raw_string_ostream ES(Err);
  DeterministicHostEnvironment Env;
  Options Opts;
  Opts.Entry = "missing";
  auto Result = runModule(*M, {}, Opts, Env, OS, ES);
  EXPECT_FALSE(static_cast<bool>(Result));
  llvm::consumeError(Result.takeError());
}
