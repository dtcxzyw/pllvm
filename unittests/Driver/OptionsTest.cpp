// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Options.h"

#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace pllvm;

static llvm::Expected<Options> parse(llvm::ArrayRef<const char *> Args) {
  return Options::parse(Args, "pllvm");
}

TEST(Options, ParsesCompilerFlags) {
  const char *Args[] = {
      "-o",  "out.o", "--target", "aarch64-linux-gnu", "-O2",      "-I",
      "inc", "--cfg", "fast=1",   "--module-path",     "foo.util", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << llvm::toString(Parsed.takeError());
  EXPECT_EQ(Parsed->Output, "out.o");
  EXPECT_EQ(Parsed->Target, "aarch64-linux-gnu");
  EXPECT_EQ(Parsed->OptLevel, "2");
  ASSERT_EQ(Parsed->SearchPaths.size(), 1u);
  EXPECT_EQ(Parsed->SearchPaths[0], "inc");
  ASSERT_EQ(Parsed->CFG.size(), 1u);
  EXPECT_EQ(Parsed->CFG[0], "fast=1");
  EXPECT_EQ(Parsed->ModulePath, "foo.util");
  ASSERT_EQ(Parsed->Inputs.size(), 1u);
  EXPECT_EQ(Parsed->Inputs[0], "in.pll");
}

TEST(Options, EmitAndPolicyFlags) {
  const char *Args[] = {"--emit-llvm", "--default-nounwind", "-g",
                        "--pgo-generate", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << llvm::toString(Parsed.takeError());
  EXPECT_TRUE(Parsed->EmitLLVM);
  EXPECT_TRUE(Parsed->DefaultNounwind);
  EXPECT_TRUE(Parsed->DebugInfo);
  EXPECT_TRUE(Parsed->PgoGenerate);
}

TEST(Options, ParsesDocumentedCAndPgoSpellings) {
  const char *CArgs[] = {"--c-include", "/opt/include", "--c-define",
                         "FEATURE=1", "in.pll"};
  auto CParsed = parse(CArgs);
  ASSERT_TRUE(static_cast<bool>(CParsed))
      << llvm::toString(CParsed.takeError());
  ASSERT_EQ(CParsed->CIncludePaths.size(), 1u);
  EXPECT_EQ(CParsed->CIncludePaths[0], "/opt/include");
  ASSERT_EQ(CParsed->CDefines.size(), 1u);
  EXPECT_EQ(CParsed->CDefines[0], "FEATURE=1");

  const char *CsArgs[] = {"--pgo-kind", "cs", "--pgo-cs", "in.pll"};
  auto CsParsed = parse(CsArgs);
  ASSERT_TRUE(static_cast<bool>(CsParsed))
      << llvm::toString(CsParsed.takeError());
  EXPECT_TRUE(CsParsed->PgoGenerate);
  EXPECT_TRUE(CsParsed->PgoContextSensitive);

  const char *SampleArgs[] = {"--pgo-sample-use", "sample.prof", "in.pll"};
  auto SampleParsed = parse(SampleArgs);
  ASSERT_TRUE(static_cast<bool>(SampleParsed))
      << llvm::toString(SampleParsed.takeError());
  EXPECT_EQ(SampleParsed->PgoSample, "sample.prof");

  const char *JoinedArgs[] = {"--pgo-use=prof.data", "--pgo-kind=ir",
                              "--default-fast-math=nnan", "--std=c11",
                              "in.pll"};
  auto JoinedParsed = parse(JoinedArgs);
  ASSERT_TRUE(static_cast<bool>(JoinedParsed))
      << llvm::toString(JoinedParsed.takeError());
  EXPECT_EQ(JoinedParsed->PgoUse, "prof.data");
  EXPECT_EQ(JoinedParsed->PgoKind, "ir");
  EXPECT_FALSE(JoinedParsed->PgoGenerate);
  EXPECT_EQ(JoinedParsed->DefaultFastMath, "nnan");
  EXPECT_EQ(JoinedParsed->CStandard, "c11");
}

TEST(Options, OptimizationRemarks) {
  const char *Args[] = {"-Rpass=inline",
                        "-Rpass=loop-vectorize",
                        "-Rpass-missed=loop-vectorize",
                        "-Rpass-analysis=loop-vectorize",
                        "-fsave-optimization-record=yaml",
                        "-foptimization-record-file=remarks.yaml",
                        "-foptimization-record-passes=loop",
                        "-fdiagnostics-show-hotness",
                        "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << llvm::toString(Parsed.takeError());
  ASSERT_EQ(Parsed->RpassRemarks.size(), 2u);
  EXPECT_EQ(Parsed->RpassRemarks[0], "inline");
  EXPECT_EQ(Parsed->RpassRemarks[1], "loop-vectorize");
  ASSERT_EQ(Parsed->RpassMissedRemarks.size(), 1u);
  EXPECT_EQ(Parsed->RpassMissedRemarks[0], "loop-vectorize");
  ASSERT_EQ(Parsed->RpassAnalysisRemarks.size(), 1u);
  EXPECT_EQ(Parsed->RpassAnalysisRemarks[0], "loop-vectorize");
  EXPECT_TRUE(Parsed->SaveOptimizationRecord);
  EXPECT_TRUE(Parsed->OptimizationRecordFormatSet);
  EXPECT_EQ(Parsed->OptimizationRecordFormat, "yaml");
  EXPECT_EQ(Parsed->OptimizationRecordFile, "remarks.yaml");
  EXPECT_EQ(Parsed->OptimizationRecordPasses, "loop");
  EXPECT_TRUE(Parsed->DiagnosticsShowHotness);
}

TEST(Options, OptimizationRecordFileImpliesSave) {
  const char *Args[] = {"-foptimization-record-file=remarks.yaml", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << llvm::toString(Parsed.takeError());
  EXPECT_TRUE(Parsed->SaveOptimizationRecord);
  EXPECT_EQ(Parsed->OptimizationRecordFile, "remarks.yaml");
}

TEST(Options, SaveOptimizationRecordFlag) {
  const char *Args[] = {"-fsave-optimization-record", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << llvm::toString(Parsed.takeError());
  EXPECT_TRUE(Parsed->SaveOptimizationRecord);
  EXPECT_TRUE(Parsed->OptimizationRecordFormat.empty());
  EXPECT_FALSE(Parsed->OptimizationRecordFormatSet);
}

TEST(Options, RejectsUnknownAndMissingArguments) {
  const char *Unknown[] = {"--not-a-real-option", "in.pll"};
  auto UnknownResult = parse(Unknown);
  EXPECT_FALSE(static_cast<bool>(UnknownResult));
  llvm::consumeError(UnknownResult.takeError());

  const char *Missing[] = {"-o"};
  auto MissingResult = parse(Missing);
  EXPECT_FALSE(static_cast<bool>(MissingResult));
  llvm::consumeError(MissingResult.takeError());
}

TEST(Options, HelpAndVersion) {
  const char *Help[] = {"--help"};
  auto HelpResult = parse(Help);
  ASSERT_TRUE(static_cast<bool>(HelpResult));
  EXPECT_TRUE(HelpResult->Help);

  const char *Version[] = {"--version"};
  auto VersionResult = parse(Version);
  ASSERT_TRUE(static_cast<bool>(VersionResult));
  EXPECT_TRUE(VersionResult->Version);
}
