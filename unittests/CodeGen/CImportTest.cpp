// SPDX-License-Identifier: Apache-2.0
#include "pllvm/CodeGen/CImport.h"

#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

#include <memory>
#include <string>

using namespace pllvm;

namespace {

struct TestHooks : codegen::CImportHooks {
  llvm::StringMap<semir::FunctionId> Functions;
  llvm::StringMap<semir::GlobalId> Globals;
  llvm::StringMap<semir::TypeId> Types;
  llvm::StringMap<std::pair<semir::TypeId, semir::ConstantId>> Constants;

  bool hasFunction(llvm::StringRef name) const override {
    return Functions.count(name) != 0;
  }
  void addFunction(llvm::StringRef name, semir::FunctionId id) override {
    Functions[name] = id;
  }
  bool hasGlobal(llvm::StringRef name) const override {
    return Globals.count(name) != 0;
  }
  void addGlobal(llvm::StringRef name, semir::GlobalId id) override {
    Globals[name] = id;
  }
  bool hasConstant(llvm::StringRef name) const override {
    return Constants.count(name) != 0;
  }
  void addConstant(llvm::StringRef name, semir::TypeId type,
                   semir::ConstantId value) override {
    Constants[name] = {type, value};
  }
  void addNamedType(llvm::StringRef name, semir::TypeId type) override {
    Types[name] = type;
  }
  void applyFunctionDefaults(semir::Function &) override {}
};

class CImportTest : public ::testing::Test {
protected:
  void SetUp() override {
    llvm::SmallString<128> directory;
    ASSERT_FALSE(
        llvm::sys::fs::createUniqueDirectory("pllvm-cimport", directory));
    Directory = directory.str().str();
  }
  void TearDown() override { llvm::sys::fs::remove_directories(Directory); }

  std::string writeHeader(llvm::StringRef name, llvm::StringRef source) {
    llvm::SmallString<128> path(Directory);
    llvm::sys::path::append(path, name);
    std::error_code error;
    llvm::raw_fd_ostream stream(path, error, llvm::sys::fs::OF_None);
    EXPECT_FALSE(static_cast<bool>(error));
    stream << source;
    stream.close();
    return path.str().str();
  }

  std::string Directory;
  SourceManager SourceManagerRef;
  DiagnosticEngine Diagnostics{SourceManagerRef};
};

TEST_F(CImportTest, ImportsRecordsEnumsTypedefsGlobalsMacrosAndFunctions) {
  semir::Module module;
  TestHooks hooks;
  codegen::CImportOptions options;
  options.TargetTriple = "x86_64-unknown-linux-gnu";
  std::string header = writeHeader("sample.h", R"c(
struct Point { int x; int y; };
typedef struct Point Point;
enum Color { Red = 1, Green = 2 };
extern int counter;
#define VALUE 42
#define NAME "pllvm"
int add(int a, int b);
)c");

  codegen::CImporter importer(module, options, hooks, Diagnostics);
  importer.importHeader(header, "c");

  ASSERT_TRUE(hooks.Types.count("c.Point"));
  ASSERT_TRUE(hooks.Types.count("c.Color"));
  semir::TypeId point = hooks.Types["c.Point"];
  const semir::Type &pointType = module.Types.get(point);
  EXPECT_EQ(pointType.Kind, semir::TypeKind::Struct);
  ASSERT_EQ(pointType.Data1, 2u);
  EXPECT_TRUE(hooks.Globals.count("c.counter"));
  EXPECT_TRUE(hooks.Constants.count("c.Red"));
  EXPECT_TRUE(hooks.Constants.count("c.VALUE"));
  EXPECT_TRUE(hooks.Constants.count("c.NAME"));
  EXPECT_TRUE(hooks.Functions.count("add"));
  EXPECT_TRUE(hooks.Functions.count("c.add"));
  EXPECT_FALSE(Diagnostics.hasErrors());
}

TEST_F(CImportTest, ReportsMissingHeaders) {
  semir::Module module;
  TestHooks hooks;
  codegen::CImportOptions options;
  options.TargetTriple = "x86_64-unknown-linux-gnu";
  codegen::CImporter importer(module, options, hooks, Diagnostics);
  importer.importHeader("definitely-missing-pllvm-header.h", "c");
  EXPECT_TRUE(Diagnostics.hasErrors());
}

TEST_F(CImportTest, ClassifiesX86Aggregates) {
  semir::Module module;
  TestHooks hooks;
  codegen::CImportOptions options;
  options.TargetTriple = "x86_64-unknown-linux-gnu";
  codegen::CImporter importer(module, options, hooks, Diagnostics);

  semir::TypeId i32 = module.Types.addInteger(32);
  semir::TypeId record =
      module.Types.addStruct({i32, i32, i32}, false, semir::NameId());
  EXPECT_TRUE(importer.isCAbiAggregate(record));

  codegen::CAbiInfo returnAbi;
  llvm::SmallVector<codegen::CAbiInfo, 2> parameterAbi;
  ASSERT_TRUE(importer.classifyCAbiSignature(record, {record}, returnAbi,
                                             parameterAbi));
  EXPECT_TRUE(returnAbi.Aggregate);
  EXPECT_TRUE(returnAbi.Supported);
  EXPECT_EQ(returnAbi.ParamParts.size(), 2u);
  ASSERT_EQ(parameterAbi.size(), 1u);
  EXPECT_TRUE(parameterAbi[0].Aggregate);
  EXPECT_EQ(parameterAbi[0].ParamParts.size(), 2u);
}

TEST_F(CImportTest, ClassifiesAArch64HomogeneousAggregates) {
  semir::Module module;
  TestHooks hooks;
  codegen::CImportOptions options;
  options.TargetTriple = "aarch64-unknown-linux-gnu";
  codegen::CImporter importer(module, options, hooks, Diagnostics);

  semir::TypeId f32 = module.Types.addFloat(semir::FloatKind::Float);
  semir::TypeId record =
      module.Types.addStruct({f32, f32}, false, semir::NameId());
  codegen::CAbiInfo returnAbi;
  llvm::SmallVector<codegen::CAbiInfo, 2> parameterAbi;
  ASSERT_TRUE(importer.classifyCAbiSignature(record, {record}, returnAbi,
                                             parameterAbi));
  EXPECT_TRUE(returnAbi.Aggregate);
  EXPECT_TRUE(returnAbi.AlignStack);
  ASSERT_EQ(returnAbi.ParamParts.size(), 1u);
  EXPECT_EQ(module.Types.get(returnAbi.ParamParts[0].Type).Kind,
            semir::TypeKind::Array);
}

} // namespace

TEST_F(CImportTest, ReportsMalformedHeaders) {
  semir::Module module;
  TestHooks hooks;
  codegen::CImportOptions options;
  options.TargetTriple = "x86_64-unknown-linux-gnu";
  std::string header = writeHeader("malformed.h", "struct Broken { int x }\n");
  codegen::CImporter importer(module, options, hooks, Diagnostics);
  importer.importHeader(header, "c");
  EXPECT_TRUE(Diagnostics.hasErrors());
}

TEST_F(CImportTest, SkipsUnsupportedAggregateAbi) {
  semir::Module module;
  TestHooks hooks;
  codegen::CImportOptions options;
  options.TargetTriple = "x86_64-unknown-linux-gnu";
  std::string header = writeHeader("unsupported.h", R"c(
struct Wide { long double value; };
struct Wide consume(struct Wide value);
)c");
  codegen::CImporter importer(module, options, hooks, Diagnostics);
  importer.importHeader(header, "c");
  EXPECT_TRUE(hooks.Types.count("c.Wide"));
  EXPECT_FALSE(hooks.Functions.count("consume"));
  EXPECT_FALSE(hooks.Functions.count("c.consume"));
}
