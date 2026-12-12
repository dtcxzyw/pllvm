// SPDX-License-Identifier: Apache-2.0
#include "pllvm/CodeGen/CodeGen.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

#include <memory>
#include <string>

using namespace llvm;

using namespace pllvm;

namespace {

class CodeGenTest : public ::testing::Test {
protected:
  void SetUp() override {
    codegen::initializeTargets();
    SmallString<128> TempDirectory;
    ASSERT_FALSE(
        sys::fs::createUniqueDirectory("pllvm-codegen", TempDirectory));
    TempDirectory = TempDirectory.str().str();
  }

  void TearDown() override { sys::fs::remove_directories(TempDirectory); }

  std::string path(StringRef Name) const {
    SmallString<128> Result(TempDirectory);
    sys::path::append(Result, Name);
    return Result.str().str();
  }

  static std::unique_ptr<llvm::Module> makeModule(LLVMContext &Context,
                                                  unsigned Functions = 1) {
    auto Module = std::make_unique<llvm::Module>("codegen-test", Context);
    for (unsigned I = 0; I != Functions; ++I) {
      llvm::Function *Function = llvm::Function::Create(
          llvm::FunctionType::get(llvm::Type::getInt32Ty(Context), false),
          llvm::GlobalValue::ExternalLinkage,
          I == 0 ? "main" : ("part" + Twine(I)).str(), *Module);
      BasicBlock *Block = BasicBlock::Create(Context, "entry", Function);
      IRBuilder<> Builder(Block);
      Builder.CreateRet(ConstantInt::get(llvm::Type::getInt32Ty(Context), I));
    }
    return Module;
  }

  std::string TempDirectory;
};

TEST_F(CodeGenTest, CanonicalizesDarwinTriples) {
  EXPECT_EQ(codegen::canonicalizeTriple("arm64-apple-darwin24.6.0"),
            "arm64-apple-macosx15.0.0");
  EXPECT_EQ(codegen::canonicalizeTriple("aarch64-apple-darwin20.0.0"),
            "arm64-apple-macosx11.0.0");
  EXPECT_EQ(codegen::canonicalizeTriple("x86_64-apple-darwin20.0.0"),
            "x86_64-apple-macosx11.0.0");
  EXPECT_EQ(codegen::canonicalizeTriple("arm64-apple-macosx13.0.0"),
            "arm64-apple-macosx13.0.0");
}

TEST_F(CodeGenTest, MapsOptimizationLevels) {
  EXPECT_EQ(codegen::parseOptimizationLevel(""), CodeGenOptLevel::None);
  EXPECT_EQ(codegen::parseOptimizationLevel("0"), CodeGenOptLevel::None);
  EXPECT_EQ(codegen::parseOptimizationLevel("1"), CodeGenOptLevel::Less);
  EXPECT_EQ(codegen::parseOptimizationLevel("2"), CodeGenOptLevel::Default);
  EXPECT_EQ(codegen::parseOptimizationLevel("3"), CodeGenOptLevel::Aggressive);
  EXPECT_EQ(codegen::parseOptimizationLevel("s"), CodeGenOptLevel::Aggressive);
  EXPECT_EQ(codegen::parseOptimizationLevel("unknown"),
            CodeGenOptLevel::Default);
}

TEST_F(CodeGenTest, CreatesHostAndCrossTargetMachines) {
  codegen::TargetSettings Host;
  auto HostMachine =
      codegen::createTargetMachine(Host, CodeGenOptLevel::Default);
  ASSERT_TRUE(static_cast<bool>(HostMachine))
      << toString(HostMachine.takeError());
  EXPECT_FALSE(
      (*HostMachine)->createDataLayout().getStringRepresentation().empty());

  codegen::TargetSettings Cross;
  Cross.Triple = "aarch64-unknown-linux-gnu";
  auto CrossMachine =
      codegen::createTargetMachine(Cross, CodeGenOptLevel::None);
  ASSERT_TRUE(static_cast<bool>(CrossMachine))
      << toString(CrossMachine.takeError());
  EXPECT_TRUE(
      StringRef((*CrossMachine)->createDataLayout().getStringRepresentation())
          .contains("e-m:e"));
}

TEST_F(CodeGenTest, RejectsUnknownTargetsAndCompression) {
  codegen::TargetSettings Unknown;
  Unknown.Triple = "not-a-real-arch-unknown-unknown";
  auto Machine = codegen::createTargetMachine(Unknown, CodeGenOptLevel::None);
  EXPECT_FALSE(static_cast<bool>(Machine));
  consumeError(Machine.takeError());

  codegen::TargetSettings Compression;
  Compression.DebugCompression = "brotli";
  auto CompressionMachine =
      codegen::createTargetMachine(Compression, CodeGenOptLevel::None);
  EXPECT_FALSE(static_cast<bool>(CompressionMachine));
  consumeError(CompressionMachine.takeError());
}

TEST_F(CodeGenTest, VerifiesValidAndInvalidModules) {
  LLVMContext Context;
  auto Valid = makeModule(Context);
  EXPECT_FALSE(static_cast<bool>(codegen::verifyModule(*Valid)));

  auto Invalid = makeModule(Context);
  llvm::Function *Function = Invalid->getFunction("main");
  Function->begin()->getTerminator()->eraseFromParent();
  auto Error = codegen::verifyModule(*Invalid);
  ASSERT_TRUE(static_cast<bool>(Error));
  EXPECT_TRUE(StringRef(toString(std::move(Error))).contains("terminator"));
}

TEST_F(CodeGenTest, WritesAllOutputFormats) {
  LLVMContext Context;
  auto Module = makeModule(Context);

  codegen::EmissionSettings Settings;
  Settings.OptLevel = CodeGenOptLevel::None;
  for (auto [Kind, Name] :
       {std::pair{codegen::OutputKind::Object, "module.o"},
        std::pair{codegen::OutputKind::Assembly, "module.s"},
        std::pair{codegen::OutputKind::Bitcode, "module.bc"},
        std::pair{codegen::OutputKind::LLVMText, "module.ll"}}) {
    Settings.Kind = Kind;
    std::string Output = path(Name);
    EXPECT_FALSE(
        static_cast<bool>(codegen::writeModule(*Module, Output, Settings)))
        << "failed to write " << Output;
    auto Buffer = MemoryBuffer::getFile(Output);
    ASSERT_TRUE(static_cast<bool>(Buffer)) << Output;
    EXPECT_FALSE((*Buffer)->getBuffer().empty()) << Output;
    EXPECT_FALSE(static_cast<bool>(sys::fs::remove(Output)));
  }
}

TEST_F(CodeGenTest, RejectsInvalidOutputPathAndModule) {
  LLVMContext Context;
  auto Module = makeModule(Context);
  codegen::EmissionSettings Settings;

  std::string MissingDirectory = path("missing/output.o");
  auto PathError = codegen::writeModule(*Module, MissingDirectory, Settings);
  ASSERT_TRUE(static_cast<bool>(PathError));
  EXPECT_TRUE(
      StringRef(toString(std::move(PathError))).contains("cannot write"));

  llvm::Function *Function = Module->getFunction("main");
  Function->begin()->getTerminator()->eraseFromParent();
  std::string Output = path("invalid.o");
  auto ModuleError = codegen::writeModule(*Module, Output, Settings);
  ASSERT_TRUE(static_cast<bool>(ModuleError));
  EXPECT_TRUE(
      StringRef(toString(std::move(ModuleError))).contains("invalid module"));
  EXPECT_FALSE(sys::fs::exists(Output));
}

TEST_F(CodeGenTest, SplitsCodeGenerationUnits) {
  LLVMContext Context;
  auto Module = makeModule(Context, 5);
  unsigned Partitions = 0;
  auto Error = codegen::emitCodeGenUnits(
      *Module, 3, [&](llvm::Module &Partition) -> llvm::Error {
        ++Partitions;
        EXPECT_NE(Partition.begin(), Partition.end());
        return llvm::Error::success();
      });
  EXPECT_FALSE(static_cast<bool>(Error));
  EXPECT_GT(Partitions, 1u);
}

TEST_F(CodeGenTest, ReportsLinkFailures) {
  codegen::LinkSettings Settings;
  Settings.Driver = codegen::LinkDriver::Subprocess;
  std::string MissingObject = path("missing.o");
  std::string Output = path("missing-executable");
  auto Error = codegen::linkExecutable({MissingObject}, Output, Settings);
  EXPECT_TRUE(static_cast<bool>(Error));
  consumeError(std::move(Error));

  Settings.Driver = codegen::LinkDriver::InProcess;
  auto InProcessError =
      codegen::linkExecutable({MissingObject}, Output, Settings);
  EXPECT_TRUE(static_cast<bool>(InProcessError));
  consumeError(std::move(InProcessError));
}

} // namespace
