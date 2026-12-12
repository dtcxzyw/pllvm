// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Ubi/Ubi.h"

#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

#include <chrono>
#include <cstdint>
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

  testing::internal::CaptureStdout();
  auto Result = runModule(*M, Args, Opts, Env, OS, ES);
  std::string Captured = testing::internal::GetCapturedStdout();
  ASSERT_TRUE(static_cast<bool>(Result)) << llvm::toString(Result.takeError());
  EXPECT_EQ(Result->ExitCode, 7);
  EXPECT_EQ(Result->Exit.Kind,
            llvm::ubi::ProgramExitInfo::ProgramExitKind::Returned);
  EXPECT_EQ(Captured, "argc=3 time=0\n");
  EXPECT_TRUE(Err.empty());
}

TEST(Ubi, FormatsPrintfConversions) {
  llvm::LLVMContext Ctx;
  auto M = parse(Ctx, R"(
    @fmt = private constant [26 x i8] c"[%s] %d %u %x %c %.2f %%\0A\00"
    @msg = private constant [3 x i8] c"hi\00"
    declare i32 @printf(ptr, ...)
    define i32 @main() {
    entry:
      %r = call i32 (ptr, ...) @printf(ptr @fmt, ptr @msg, i32 -7,
                                       i32 42, i32 255, i32 65, double 1.5)
      ret i32 0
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

  testing::internal::CaptureStdout();
  auto Result = runModule(*M, {"prog"}, Opts, Env, OS, ES);
  std::string Captured = testing::internal::GetCapturedStdout();
  ASSERT_TRUE(static_cast<bool>(Result)) << llvm::toString(Result.takeError());
  EXPECT_EQ(Captured, "[hi] -7 42 ff A 1.50 %\n");
  EXPECT_TRUE(Err.empty());
}

TEST(Ubi, WritesThroughStdioGlobals) {
  llvm::LLVMContext Ctx;
  auto M = parse(Ctx, R"(
    @stdout = external global ptr
    @stderr = external global ptr
    @out_fmt = private constant [8 x i8] c"out=%d\0A\00"
    @err_msg = private constant [11 x i8] c"to-stderr\0A\00"
    declare i32 @fprintf(ptr, ptr, ...)
    declare i32 @fputs(ptr, ptr)
    define i32 @main() {
    entry:
      %out = load ptr, ptr @stdout, align 8
      %r1 = call i32 (ptr, ptr, ...) @fprintf(ptr %out, ptr @out_fmt, i32 7)
      %err = load ptr, ptr @stderr, align 8
      %r2 = call i32 @fputs(ptr @err_msg, ptr %err)
      ret i32 0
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

  testing::internal::CaptureStdout();
  testing::internal::CaptureStderr();
  auto Result = runModule(*M, {"prog"}, Opts, Env, OS, ES);
  std::string CapturedOut = testing::internal::GetCapturedStdout();
  std::string CapturedErr = testing::internal::GetCapturedStderr();
  ASSERT_TRUE(static_cast<bool>(Result)) << llvm::toString(Result.takeError());
  EXPECT_EQ(Result->ExitCode, 0);
  EXPECT_EQ(CapturedOut, "out=7\n");
  EXPECT_EQ(CapturedErr, "to-stderr\n");
  EXPECT_TRUE(Err.empty());
}

namespace {

class FixedHostEnvironment final : public HostEnvironment {
public:
  explicit FixedHostEnvironment(std::chrono::nanoseconds Now) : Now(Now) {}

  std::chrono::nanoseconds clockGetTime(int) const override { return Now; }

private:
  std::chrono::nanoseconds Now;
};

} // namespace

TEST(Ubi, ClockGetTimeReportsOverflowWithoutWrapping) {
  llvm::LLVMContext Ctx;
  auto M = parse(Ctx, R"(
    target datalayout = "e-m:e-p:32:32-p270:32:32-p271:32:32-p272:64:64-i128:128-f64:32:64-f80:32-n8:16:32-S128"
    target triple = "i386-unknown-linux-gnu"
    @ts = global [8 x i8] zeroinitializer, align 4
    declare i32 @clock_gettime(i32, ptr)
    define i32 @main() {
    entry:
      %r = call i32 @clock_gettime(i32 0, ptr @ts)
      ret i32 %r
    }
  )");
  ASSERT_TRUE(M);

  std::string Out;
  std::string Err;
  llvm::raw_string_ostream OS(Out);
  llvm::raw_string_ostream ES(Err);
  FixedHostEnvironment Env(std::chrono::seconds(uint64_t{1} << 31));
  Options Opts;
  Opts.Deterministic = true;

  auto Result = runModule(*M, {"prog"}, Opts, Env, OS, ES);
  ASSERT_TRUE(static_cast<bool>(Result)) << llvm::toString(Result.takeError());
  ASSERT_TRUE(Result->ReturnValue.isInteger());
  EXPECT_EQ(Result->ReturnValue.asInteger().getSExtValue(), -1);
  EXPECT_TRUE(Err.empty());
}

TEST(Ubi, ClockGetTimeOverflowSetsErrno) {
  llvm::LLVMContext Ctx;
  auto M = parse(Ctx, R"(
    target datalayout = "e-m:e-p:32:32-p270:32:32-p271:32:32-p272:64:64-i128:128-f64:32:64-f80:32-n8:16:32-S128"
    target triple = "i386-unknown-linux-gnu"
    @ts = global [8 x i8] zeroinitializer, align 4
    declare i32 @clock_gettime(i32, ptr)
    declare ptr @__errno_location()
    define i32 @main() {
    entry:
      %r = call i32 @clock_gettime(i32 0, ptr @ts)
      %p = call ptr @__errno_location()
      %e = load i32, ptr %p, align 4
      ret i32 %e
    }
  )");
  ASSERT_TRUE(M);

  std::string Out;
  std::string Err;
  llvm::raw_string_ostream OS(Out);
  llvm::raw_string_ostream ES(Err);
  FixedHostEnvironment Env(std::chrono::seconds(uint64_t{1} << 31));
  Options Opts;
  Opts.Deterministic = true;

  auto Result = runModule(*M, {"prog"}, Opts, Env, OS, ES);
  ASSERT_TRUE(static_cast<bool>(Result)) << llvm::toString(Result.takeError());
  ASSERT_TRUE(Result->ReturnValue.isInteger());
  EXPECT_EQ(Result->ReturnValue.asInteger().getSExtValue(), 75);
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
