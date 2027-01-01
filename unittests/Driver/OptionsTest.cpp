// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Options.h"

#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace llvm;

using namespace pllvm;

static Expected<Options> parse(ArrayRef<const char *> Args) {
  return Options::parse(Args);
}

TEST(Options, ColorModes) {
  const char *Auto[] = {"--color=auto", "in.pll"};
  auto AutoParsed = parse(Auto);
  ASSERT_TRUE(static_cast<bool>(AutoParsed))
      << toString(AutoParsed.takeError());
  EXPECT_EQ(AutoParsed->Color, ColorMode::Auto);

  const char *Always[] = {"--color", "always", "in.pll"};
  auto AlwaysParsed = parse(Always);
  ASSERT_TRUE(static_cast<bool>(AlwaysParsed))
      << toString(AlwaysParsed.takeError());
  EXPECT_EQ(AlwaysParsed->Color, ColorMode::Always);

  const char *Never[] = {"--color=never", "in.pll"};
  auto NeverParsed = parse(Never);
  ASSERT_TRUE(static_cast<bool>(NeverParsed))
      << toString(NeverParsed.takeError());
  EXPECT_EQ(NeverParsed->Color, ColorMode::Never);

  const char *Invalid[] = {"--color=sometimes", "in.pll"};
  auto InvalidParsed = parse(Invalid);
  EXPECT_FALSE(static_cast<bool>(InvalidParsed));
  consumeError(InvalidParsed.takeError());
}

TEST(Options, WarningLevels) {
  const char *Default[] = {"in.pll"};
  auto DefaultParsed = parse(Default);
  ASSERT_TRUE(static_cast<bool>(DefaultParsed))
      << toString(DefaultParsed.takeError());
  EXPECT_FALSE(DefaultParsed->WarnExtra);

  const char *Extra[] = {"-Wextra", "in.pll"};
  auto ExtraParsed = parse(Extra);
  ASSERT_TRUE(static_cast<bool>(ExtraParsed))
      << toString(ExtraParsed.takeError());
  EXPECT_TRUE(ExtraParsed->WarnExtra);

  const char *Disabled[] = {"-Wextra", "-Wno-extra", "in.pll"};
  auto DisabledParsed = parse(Disabled);
  ASSERT_TRUE(static_cast<bool>(DisabledParsed))
      << toString(DisabledParsed.takeError());
  EXPECT_FALSE(DisabledParsed->WarnExtra);
}

TEST(Options, ParsesCompilerFlags) {
  const char *Args[] = {
      "-o",  "out.o", "--target", "aarch64-linux-gnu", "-O2",      "-I",
      "inc", "--cfg", "fast=1",   "--module-path",     "foo.util", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << toString(Parsed.takeError());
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

TEST(Options, ParsesMacOSLinkOptions) {
  const char *Args[] = {"--target",
                        "x86_64-apple-darwin",
                        "--deployment-target",
                        "13.0",
                        "--rpath",
                        "@loader_path/../lib",
                        "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << toString(Parsed.takeError());
  EXPECT_EQ(Parsed->Target, "x86_64-apple-darwin");
  EXPECT_EQ(Parsed->DeploymentTarget, "13.0");
  ASSERT_EQ(Parsed->RPaths.size(), 1u);
  EXPECT_EQ(Parsed->RPaths[0], "@loader_path/../lib");

  const char *Invalid[] = {"--deployment-target", "not-a-version", "in.pll"};
  auto InvalidParsed = parse(Invalid);
  EXPECT_FALSE(static_cast<bool>(InvalidParsed));
  consumeError(InvalidParsed.takeError());

  const char *WrongTarget[] = {"--target", "x86_64-pc-linux-gnu",
                               "--deployment-target", "13.0", "in.pll"};
  auto WrongTargetParsed = parse(WrongTarget);
  EXPECT_FALSE(static_cast<bool>(WrongTargetParsed));
  consumeError(WrongTargetParsed.takeError());
}

TEST(Options, JoinedClangSpellings) {
  const char *Args[] = {
      "--target=aarch64-linux-gnu", "-fdebug-compilation-dir=/build",
      "-ffile-prefix-map=/a=/b", "-fdebug-prefix-map=/c=/d", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << toString(Parsed.takeError());
  EXPECT_EQ(Parsed->Target, "aarch64-linux-gnu");
  EXPECT_EQ(Parsed->DebugCompilationDir, "/build");
  ASSERT_EQ(Parsed->PathRemaps.size(), 2u);
  EXPECT_EQ(Parsed->PathRemaps[0], "/a=/b");
  EXPECT_EQ(Parsed->PathRemaps[1], "/c=/d");
}

TEST(Options, EmitAndPolicyFlags) {
  const char *Args[] = {"--emit-llvm", "--default-nounwind", "-g",
                        "--pgo-generate", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << toString(Parsed.takeError());
  EXPECT_TRUE(Parsed->EmitLLVM);
  EXPECT_TRUE(Parsed->DefaultNounwind);
  EXPECT_TRUE(Parsed->DebugInfo);
  EXPECT_TRUE(Parsed->PgoGenerate);
}

TEST(Options, KeepIRFlags) {
  const char *KeepArgs[] = {"--keep-ir", "in.pll"};
  auto Keep = parse(KeepArgs);
  ASSERT_TRUE(static_cast<bool>(Keep)) << toString(Keep.takeError());
  EXPECT_TRUE(Keep->KeepIR);
  EXPECT_TRUE(Keep->EmitIROnErrorPath.empty());

  const char *PathArgs[] = {"--emit-ir-on-error", "failed.ll", "in.pll"};
  auto Path = parse(PathArgs);
  ASSERT_TRUE(static_cast<bool>(Path)) << toString(Path.takeError());
  EXPECT_FALSE(Path->KeepIR);
  EXPECT_EQ(Path->EmitIROnErrorPath, "failed.ll");
}

TEST(Options, ModuleRoots) {
  const char *Args[] = {"--module-root", "pkg=src", "--module-root",
                        "dep=api/src", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << toString(Parsed.takeError());
  ASSERT_EQ(Parsed->ModuleRoots.size(), 2u);
  EXPECT_EQ(Parsed->ModuleRoots[0], "pkg=src");
  EXPECT_EQ(Parsed->ModuleRoots[1], "dep=api/src");
}

TEST(Options, ParsesDocumentedCAndPgoSpellings) {
  const char *CArgs[] = {"--c-include", "/opt/include", "--c-define",
                         "FEATURE=1", "in.pll"};
  auto CParsed = parse(CArgs);
  ASSERT_TRUE(static_cast<bool>(CParsed)) << toString(CParsed.takeError());
  ASSERT_EQ(CParsed->CIncludePaths.size(), 1u);
  EXPECT_EQ(CParsed->CIncludePaths[0], "/opt/include");
  ASSERT_EQ(CParsed->CDefines.size(), 1u);
  EXPECT_EQ(CParsed->CDefines[0], "FEATURE=1");

  const char *CsArgs[] = {"--pgo-kind", "cs", "--pgo-cs", "in.pll"};
  auto CsParsed = parse(CsArgs);
  ASSERT_TRUE(static_cast<bool>(CsParsed)) << toString(CsParsed.takeError());
  EXPECT_TRUE(CsParsed->PgoGenerate);
  EXPECT_TRUE(CsParsed->PgoContextSensitive);

  const char *SampleArgs[] = {"--pgo-sample-use", "sample.prof", "in.pll"};
  auto SampleParsed = parse(SampleArgs);
  ASSERT_TRUE(static_cast<bool>(SampleParsed))
      << toString(SampleParsed.takeError());
  EXPECT_EQ(SampleParsed->PgoSample, "sample.prof");

  const char *JoinedArgs[] = {"--pgo-use=prof.data", "--pgo-kind=ir",
                              "--default-fast-math=nnan", "--std=c11",
                              "in.pll"};
  auto JoinedParsed = parse(JoinedArgs);
  ASSERT_TRUE(static_cast<bool>(JoinedParsed))
      << toString(JoinedParsed.takeError());
  EXPECT_EQ(JoinedParsed->PgoUse, "prof.data");
  EXPECT_EQ(JoinedParsed->PgoKind, "ir");
  EXPECT_FALSE(JoinedParsed->PgoGenerate);
  EXPECT_EQ(JoinedParsed->DefaultFastMath, "nnan");
  EXPECT_EQ(JoinedParsed->CStandard, "c11");
}

TEST(Options, CompressionSpellings) {
  const char *BareArgs[] = {"-gz", "in.pll"};
  auto Bare = parse(BareArgs);
  ASSERT_TRUE(static_cast<bool>(Bare)) << toString(Bare.takeError());
  EXPECT_EQ(Bare->DebugCompression, "zlib");
  ASSERT_EQ(Bare->Inputs.size(), 1u);
  EXPECT_EQ(Bare->Inputs[0], "in.pll");

  const char *SeparateArgs[] = {"-gz", "zstd", "in.pll"};
  auto Separate = parse(SeparateArgs);
  ASSERT_TRUE(static_cast<bool>(Separate)) << toString(Separate.takeError());
  EXPECT_EQ(Separate->DebugCompression, "zstd");
  ASSERT_EQ(Separate->Inputs.size(), 1u);
  EXPECT_EQ(Separate->Inputs[0], "in.pll");

  const char *JoinedArgs[] = {"-gz=none", "in.pll"};
  auto Joined = parse(JoinedArgs);
  ASSERT_TRUE(static_cast<bool>(Joined)) << toString(Joined.takeError());
  EXPECT_EQ(Joined->DebugCompression, "none");
  ASSERT_EQ(Joined->Inputs.size(), 1u);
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
  ASSERT_TRUE(static_cast<bool>(Parsed)) << toString(Parsed.takeError());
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

TEST(Options, RemarkGroupsAndNegatedFlags) {
  const char *GroupArgs[] = {"-Rpass", "-Rinline", "in.pll"};
  auto Groups = parse(GroupArgs);
  ASSERT_TRUE(static_cast<bool>(Groups)) << toString(Groups.takeError());
  ASSERT_EQ(Groups->RemarkGroups.size(), 2u);
  EXPECT_EQ(Groups->RemarkGroups[0], "pass");
  EXPECT_EQ(Groups->RemarkGroups[1], "inline");

  const char *NoSaveArgs[] = {"-foptimization-record-file=remarks.yaml",
                              "-fno-save-optimization-record", "in.pll"};
  auto NoSave = parse(NoSaveArgs);
  ASSERT_TRUE(static_cast<bool>(NoSave)) << toString(NoSave.takeError());
  EXPECT_FALSE(NoSave->SaveOptimizationRecord);

  const char *SaveArgs[] = {"-fno-save-optimization-record",
                            "-foptimization-record-passes=loop", "in.pll"};
  auto Save = parse(SaveArgs);
  ASSERT_TRUE(static_cast<bool>(Save)) << toString(Save.takeError());
  EXPECT_TRUE(Save->SaveOptimizationRecord);

  const char *NoHotnessArgs[] = {"-fdiagnostics-show-hotness",
                                 "-fno-diagnostics-show-hotness", "in.pll"};
  auto NoHotness = parse(NoHotnessArgs);
  ASSERT_TRUE(static_cast<bool>(NoHotness)) << toString(NoHotness.takeError());
  EXPECT_FALSE(NoHotness->DiagnosticsShowHotness);
}

TEST(Options, OptimizationRecordFileImpliesSave) {
  const char *Args[] = {"-foptimization-record-file=remarks.yaml", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << toString(Parsed.takeError());
  EXPECT_TRUE(Parsed->SaveOptimizationRecord);
  EXPECT_EQ(Parsed->OptimizationRecordFile, "remarks.yaml");
}

TEST(Options, OptimizationRecordPassesImpliesSave) {
  const char *Args[] = {"-foptimization-record-passes=loop", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << toString(Parsed.takeError());
  EXPECT_TRUE(Parsed->SaveOptimizationRecord);
  EXPECT_EQ(Parsed->OptimizationRecordPasses, "loop");

  const char *EmptyArgs[] = {"-foptimization-record-passes=", "in.pll"};
  auto Empty = parse(EmptyArgs);
  ASSERT_TRUE(static_cast<bool>(Empty)) << toString(Empty.takeError());
  EXPECT_TRUE(Empty->SaveOptimizationRecord);
  EXPECT_TRUE(Empty->OptimizationRecordPasses.empty());
}

TEST(Options, EmptyOptimizationRecordFileDoesNotSave) {
  const char *Args[] = {"-foptimization-record-file=", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << toString(Parsed.takeError());
  EXPECT_FALSE(Parsed->SaveOptimizationRecord);
  EXPECT_TRUE(Parsed->OptimizationRecordFile.empty());
}

TEST(Options, SaveOptimizationRecordFlag) {
  const char *Args[] = {"-fsave-optimization-record", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << toString(Parsed.takeError());
  EXPECT_TRUE(Parsed->SaveOptimizationRecord);
  EXPECT_TRUE(Parsed->OptimizationRecordFormat.empty());
  EXPECT_FALSE(Parsed->OptimizationRecordFormatSet);
}

TEST(Options, RejectsUnknownAndMissingArguments) {
  const char *Unknown[] = {"--not-a-real-option", "in.pll"};
  auto UnknownResult = parse(Unknown);
  EXPECT_FALSE(static_cast<bool>(UnknownResult));
  consumeError(UnknownResult.takeError());

  const char *Missing[] = {"-o"};
  auto MissingResult = parse(Missing);
  EXPECT_FALSE(static_cast<bool>(MissingResult));
  consumeError(MissingResult.takeError());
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

TEST(Options, LinkArtifactModes) {
  const char *SharedArgs[] = {"--shared", "-o", "lib.so", "in.pll"};
  auto Shared = parse(SharedArgs);
  ASSERT_TRUE(static_cast<bool>(Shared)) << toString(Shared.takeError());
  EXPECT_TRUE(Shared->Shared);
  EXPECT_FALSE(Shared->StaticLib);

  const char *StaticArgs[] = {"--static-lib", "-o", "lib.a", "--link-object",
                              "a.o"};
  auto Static = parse(StaticArgs);
  ASSERT_TRUE(static_cast<bool>(Static)) << toString(Static.takeError());
  EXPECT_TRUE(Static->StaticLib);
  EXPECT_FALSE(Static->Shared);
  ASSERT_EQ(Static->LinkObjects.size(), 1u);
  EXPECT_EQ(Static->LinkObjects[0], "a.o");

  const char *Conflict[] = {"--shared", "--static-lib", "in.pll"};
  auto ConflictResult = parse(Conflict);
  EXPECT_FALSE(static_cast<bool>(ConflictResult));
  consumeError(ConflictResult.takeError());

  const char *EmitConflict[] = {"--shared", "--emit-obj", "in.pll"};
  auto EmitConflictResult = parse(EmitConflict);
  EXPECT_FALSE(static_cast<bool>(EmitConflictResult));
  consumeError(EmitConflictResult.takeError());
}

TEST(Options, WindowsSubsystem) {
  const char *Args[] = {"--subsystem", "windows", "in.pll"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << toString(Parsed.takeError());
  EXPECT_EQ(Parsed->Subsystem, "windows");

  const char *Invalid[] = {"--subsystem", "efi", "in.pll"};
  auto InvalidResult = parse(Invalid);
  EXPECT_FALSE(static_cast<bool>(InvalidResult));
  consumeError(InvalidResult.takeError());

  const char *Shared[] = {"--subsystem", "windows", "--shared", "in.pll"};
  auto SharedResult = parse(Shared);
  EXPECT_FALSE(static_cast<bool>(SharedResult));
  consumeError(SharedResult.takeError());
}

TEST(Options, UbiInterpretation) {
  const char *Args[] = {"--ubi",
                        "--ubi-deterministic",
                        "--ubi-max-mem",
                        "1024",
                        "--ubi-max-steps",
                        "99",
                        "--ubi-max-stack-depth",
                        "8192",
                        "--ubi-seed",
                        "7",
                        "--ubi-entry",
                        "start",
                        "in.ll",
                        "--",
                        "alpha",
                        "beta"};
  auto Parsed = parse(Args);
  ASSERT_TRUE(static_cast<bool>(Parsed)) << toString(Parsed.takeError());
  EXPECT_TRUE(Parsed->Ubi);
  EXPECT_TRUE(Parsed->UbiDeterministic);
  EXPECT_EQ(Parsed->UbiMaxMem, 1024u);
  EXPECT_EQ(Parsed->UbiMaxSteps, 99u);
  EXPECT_EQ(Parsed->UbiMaxStackDepth, 8192u);
  EXPECT_EQ(Parsed->UbiSeed, 7u);
  EXPECT_EQ(Parsed->UbiEntry, "start");
  ASSERT_EQ(Parsed->Inputs.size(), 1u);
  EXPECT_EQ(Parsed->Inputs[0], "in.ll");
  ASSERT_EQ(Parsed->RunArgs.size(), 2u);
  EXPECT_EQ(Parsed->RunArgs[0], "alpha");
  EXPECT_EQ(Parsed->RunArgs[1], "beta");

  const char *Invalid[] = {"--ubi-max-mem", "not-a-number", "in.ll"};
  auto InvalidResult = parse(Invalid);
  EXPECT_FALSE(static_cast<bool>(InvalidResult));
  consumeError(InvalidResult.takeError());

  const char *InvalidStackDepth[] = {"--ubi-max-stack-depth", "not-a-number",
                                     "in.ll"};
  auto InvalidStackDepthResult = parse(InvalidStackDepth);
  EXPECT_FALSE(static_cast<bool>(InvalidStackDepthResult));
  consumeError(InvalidStackDepthResult.takeError());
}
