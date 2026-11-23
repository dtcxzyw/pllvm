// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Options.h"

#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace pllvm;

namespace {
llvm::Expected<Options> parse(llvm::ArrayRef<const char *> args) {
  return Options::parse(args, "pllvm");
}
} // namespace

TEST(Options, ParsesCompilerFlags) {
  const char *args[] = {
      "-o",  "out.o", "--target", "aarch64-linux-gnu", "-O2",      "-I",
      "inc", "--cfg", "fast=1",   "--module-path",     "foo.util", "in.pll"};
  auto parsed = parse(args);
  ASSERT_TRUE(static_cast<bool>(parsed)) << llvm::toString(parsed.takeError());
  EXPECT_EQ(parsed->Output, "out.o");
  EXPECT_EQ(parsed->Target, "aarch64-linux-gnu");
  EXPECT_EQ(parsed->OptLevel, "2");
  ASSERT_EQ(parsed->SearchPaths.size(), 1u);
  EXPECT_EQ(parsed->SearchPaths[0], "inc");
  ASSERT_EQ(parsed->CFG.size(), 1u);
  EXPECT_EQ(parsed->CFG[0], "fast=1");
  EXPECT_EQ(parsed->ModulePath, "foo.util");
  ASSERT_EQ(parsed->Inputs.size(), 1u);
  EXPECT_EQ(parsed->Inputs[0], "in.pll");
}

TEST(Options, EmitAndPolicyFlags) {
  const char *args[] = {"--emit-llvm", "--default-nounwind", "-g",
                        "--pgo-generate", "in.pll"};
  auto parsed = parse(args);
  ASSERT_TRUE(static_cast<bool>(parsed)) << llvm::toString(parsed.takeError());
  EXPECT_TRUE(parsed->EmitLLVM);
  EXPECT_TRUE(parsed->DefaultNounwind);
  EXPECT_TRUE(parsed->DebugInfo);
  EXPECT_TRUE(parsed->PgoGenerate);
}

TEST(Options, ParsesDocumentedCAndPgoSpellings) {
  const char *cArgs[] = {"--c-include", "/opt/include", "--c-define",
                         "FEATURE=1", "in.pll"};
  auto cParsed = parse(cArgs);
  ASSERT_TRUE(static_cast<bool>(cParsed))
      << llvm::toString(cParsed.takeError());
  ASSERT_EQ(cParsed->CIncludePaths.size(), 1u);
  EXPECT_EQ(cParsed->CIncludePaths[0], "/opt/include");
  ASSERT_EQ(cParsed->CDefines.size(), 1u);
  EXPECT_EQ(cParsed->CDefines[0], "FEATURE=1");

  const char *csArgs[] = {"--pgo-kind", "cs", "--pgo-cs", "in.pll"};
  auto csParsed = parse(csArgs);
  ASSERT_TRUE(static_cast<bool>(csParsed))
      << llvm::toString(csParsed.takeError());
  EXPECT_TRUE(csParsed->PgoGenerate);
  EXPECT_TRUE(csParsed->PgoContextSensitive);

  const char *sampleArgs[] = {"--pgo-sample-use", "sample.prof", "in.pll"};
  auto sampleParsed = parse(sampleArgs);
  ASSERT_TRUE(static_cast<bool>(sampleParsed))
      << llvm::toString(sampleParsed.takeError());
  EXPECT_EQ(sampleParsed->PgoSample, "sample.prof");

  const char *joinedArgs[] = {"--pgo-use=prof.data", "--pgo-kind=ir",
                              "--default-fast-math=nnan", "--std=c11",
                              "in.pll"};
  auto joinedParsed = parse(joinedArgs);
  ASSERT_TRUE(static_cast<bool>(joinedParsed))
      << llvm::toString(joinedParsed.takeError());
  EXPECT_EQ(joinedParsed->PgoUse, "prof.data");
  EXPECT_EQ(joinedParsed->PgoKind, "ir");
  EXPECT_FALSE(joinedParsed->PgoGenerate);
  EXPECT_EQ(joinedParsed->DefaultFastMath, "nnan");
  EXPECT_EQ(joinedParsed->CStandard, "c11");
}

TEST(Options, RejectsUnknownAndMissingArguments) {
  const char *unknown[] = {"--not-a-real-option", "in.pll"};
  auto unknownResult = parse(unknown);
  EXPECT_FALSE(static_cast<bool>(unknownResult));
  llvm::consumeError(unknownResult.takeError());

  const char *missing[] = {"-o"};
  auto missingResult = parse(missing);
  EXPECT_FALSE(static_cast<bool>(missingResult));
  llvm::consumeError(missingResult.takeError());
}

TEST(Options, HelpAndVersion) {
  const char *help[] = {"--help"};
  auto helpResult = parse(help);
  ASSERT_TRUE(static_cast<bool>(helpResult));
  EXPECT_TRUE(helpResult->Help);

  const char *version[] = {"--version"};
  auto versionResult = parse(version);
  ASSERT_TRUE(static_cast<bool>(versionResult));
  EXPECT_TRUE(versionResult->Version);
}
