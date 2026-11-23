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

using namespace pllvm;

namespace {

class CodeGenTest : public ::testing::Test {
protected:
  void SetUp() override {
    codegen::initializeTargets();
    llvm::SmallString<128> tempDirectory;
    ASSERT_FALSE(
        llvm::sys::fs::createUniqueDirectory("pllvm-codegen", tempDirectory));
    TempDirectory = tempDirectory.str().str();
  }

  void TearDown() override { llvm::sys::fs::remove_directories(TempDirectory); }

  std::string path(llvm::StringRef name) const {
    llvm::SmallString<128> result(TempDirectory);
    llvm::sys::path::append(result, name);
    return result.str().str();
  }

  static std::unique_ptr<llvm::Module> makeModule(llvm::LLVMContext &context,
                                                  unsigned functions = 1) {
    auto module = std::make_unique<llvm::Module>("codegen-test", context);
    for (unsigned i = 0; i != functions; ++i) {
      llvm::Function *function = llvm::Function::Create(
          llvm::FunctionType::get(llvm::Type::getInt32Ty(context), false),
          llvm::GlobalValue::ExternalLinkage,
          i == 0 ? "main" : ("part" + llvm::Twine(i)).str(), *module);
      llvm::BasicBlock *block =
          llvm::BasicBlock::Create(context, "entry", function);
      llvm::IRBuilder<> builder(block);
      builder.CreateRet(
          llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), i));
    }
    return module;
  }

  std::string TempDirectory;
};

TEST_F(CodeGenTest, MapsOptimizationLevels) {
  EXPECT_EQ(codegen::parseOptimizationLevel(""), llvm::CodeGenOptLevel::None);
  EXPECT_EQ(codegen::parseOptimizationLevel("0"), llvm::CodeGenOptLevel::None);
  EXPECT_EQ(codegen::parseOptimizationLevel("1"), llvm::CodeGenOptLevel::Less);
  EXPECT_EQ(codegen::parseOptimizationLevel("2"),
            llvm::CodeGenOptLevel::Default);
  EXPECT_EQ(codegen::parseOptimizationLevel("3"),
            llvm::CodeGenOptLevel::Aggressive);
  EXPECT_EQ(codegen::parseOptimizationLevel("s"),
            llvm::CodeGenOptLevel::Aggressive);
  EXPECT_EQ(codegen::parseOptimizationLevel("unknown"),
            llvm::CodeGenOptLevel::Default);
}

TEST_F(CodeGenTest, CreatesHostAndCrossTargetMachines) {
  codegen::TargetSettings host;
  auto hostMachine =
      codegen::createTargetMachine(host, llvm::CodeGenOptLevel::Default);
  ASSERT_TRUE(static_cast<bool>(hostMachine))
      << llvm::toString(hostMachine.takeError());
  EXPECT_FALSE(
      (*hostMachine)->createDataLayout().getStringRepresentation().empty());

  codegen::TargetSettings cross;
  cross.Triple = "aarch64-unknown-linux-gnu";
  auto crossMachine =
      codegen::createTargetMachine(cross, llvm::CodeGenOptLevel::None);
  ASSERT_TRUE(static_cast<bool>(crossMachine))
      << llvm::toString(crossMachine.takeError());
  EXPECT_TRUE(llvm::StringRef(
                  (*crossMachine)->createDataLayout().getStringRepresentation())
                  .contains("e-m:e"));
}

TEST_F(CodeGenTest, RejectsUnknownTargetsAndCompression) {
  codegen::TargetSettings unknown;
  unknown.Triple = "not-a-real-arch-unknown-unknown";
  auto machine =
      codegen::createTargetMachine(unknown, llvm::CodeGenOptLevel::None);
  EXPECT_FALSE(static_cast<bool>(machine));
  llvm::consumeError(machine.takeError());

  codegen::TargetSettings compression;
  compression.DebugCompression = "brotli";
  auto compressionMachine =
      codegen::createTargetMachine(compression, llvm::CodeGenOptLevel::None);
  EXPECT_FALSE(static_cast<bool>(compressionMachine));
  llvm::consumeError(compressionMachine.takeError());
}

TEST_F(CodeGenTest, VerifiesValidAndInvalidModules) {
  llvm::LLVMContext context;
  auto valid = makeModule(context);
  EXPECT_FALSE(static_cast<bool>(codegen::verifyModule(*valid)));

  auto invalid = makeModule(context);
  llvm::Function *function = invalid->getFunction("main");
  function->begin()->getTerminator()->eraseFromParent();
  auto error = codegen::verifyModule(*invalid);
  ASSERT_TRUE(static_cast<bool>(error));
  EXPECT_TRUE(
      llvm::StringRef(llvm::toString(std::move(error))).contains("terminator"));
}

TEST_F(CodeGenTest, WritesAllOutputFormats) {
  llvm::LLVMContext context;
  auto module = makeModule(context);

  codegen::EmissionSettings settings;
  settings.OptLevel = llvm::CodeGenOptLevel::None;
  for (auto [kind, name] :
       {std::pair{codegen::OutputKind::Object, "module.o"},
        std::pair{codegen::OutputKind::Assembly, "module.s"},
        std::pair{codegen::OutputKind::Bitcode, "module.bc"},
        std::pair{codegen::OutputKind::LLVMText, "module.ll"}}) {
    settings.Kind = kind;
    std::string output = path(name);
    EXPECT_FALSE(
        static_cast<bool>(codegen::writeModule(*module, output, settings)))
        << "failed to write " << output;
    auto buffer = llvm::MemoryBuffer::getFile(output);
    ASSERT_TRUE(static_cast<bool>(buffer)) << output;
    EXPECT_FALSE((*buffer)->getBuffer().empty()) << output;
    EXPECT_FALSE(static_cast<bool>(llvm::sys::fs::remove(output)));
  }
}

TEST_F(CodeGenTest, RejectsInvalidOutputPathAndModule) {
  llvm::LLVMContext context;
  auto module = makeModule(context);
  codegen::EmissionSettings settings;

  std::string missingDirectory = path("missing/output.o");
  auto pathError = codegen::writeModule(*module, missingDirectory, settings);
  ASSERT_TRUE(static_cast<bool>(pathError));
  EXPECT_TRUE(llvm::StringRef(llvm::toString(std::move(pathError)))
                  .contains("cannot write"));

  llvm::Function *function = module->getFunction("main");
  function->begin()->getTerminator()->eraseFromParent();
  std::string output = path("invalid.o");
  auto moduleError = codegen::writeModule(*module, output, settings);
  ASSERT_TRUE(static_cast<bool>(moduleError));
  EXPECT_TRUE(llvm::StringRef(llvm::toString(std::move(moduleError)))
                  .contains("invalid module"));
  EXPECT_FALSE(llvm::sys::fs::exists(output));
}

TEST_F(CodeGenTest, SplitsCodeGenerationUnits) {
  llvm::LLVMContext context;
  auto module = makeModule(context, 5);
  unsigned partitions = 0;
  auto error = codegen::emitCodeGenUnits(
      *module, 3, [&](llvm::Module &partition) -> llvm::Error {
        ++partitions;
        EXPECT_NE(partition.begin(), partition.end());
        return llvm::Error::success();
      });
  EXPECT_FALSE(static_cast<bool>(error));
  EXPECT_GT(partitions, 1u);
}

TEST_F(CodeGenTest, ReportsLinkFailures) {
  codegen::LinkSettings settings;
  settings.Driver = codegen::LinkDriver::Subprocess;
  std::string missingObject = path("missing.o");
  std::string output = path("missing-executable");
  auto error = codegen::linkExecutable({missingObject}, output, settings);
  EXPECT_TRUE(static_cast<bool>(error));
  llvm::consumeError(std::move(error));

  settings.Driver = codegen::LinkDriver::InProcess;
  auto inProcessError =
      codegen::linkExecutable({missingObject}, output, settings);
  EXPECT_TRUE(static_cast<bool>(inProcessError));
  llvm::consumeError(std::move(inProcessError));
}

} // namespace
