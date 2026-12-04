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

  bool hasFunction(llvm::StringRef Name) const override {
    return Functions.count(Name) != 0;
  }
  void addFunction(llvm::StringRef Name, semir::FunctionId Id) override {
    Functions[Name] = Id;
  }
  bool hasGlobal(llvm::StringRef Name) const override {
    return Globals.count(Name) != 0;
  }
  void addGlobal(llvm::StringRef Name, semir::GlobalId Id) override {
    Globals[Name] = Id;
  }
  bool hasConstant(llvm::StringRef Name) const override {
    return Constants.count(Name) != 0;
  }
  void addConstant(llvm::StringRef Name, semir::TypeId Type,
                   semir::ConstantId Value) override {
    Constants[Name] = {Type, Value};
  }
  void addNamedType(llvm::StringRef Name, semir::TypeId Type) override {
    Types[Name] = Type;
  }
  void applyFunctionDefaults(semir::Function &) override {}
  bool exportsDeclarations() const override { return false; }
};

class CImportTest : public ::testing::Test {
protected:
  void SetUp() override {
    llvm::SmallString<128> Path;
    ASSERT_FALSE(llvm::sys::fs::createUniqueDirectory("pllvm-cimport", Path));
    Directory = Path.str().str();
  }
  void TearDown() override { llvm::sys::fs::remove_directories(Directory); }

  std::string writeHeader(llvm::StringRef Name, llvm::StringRef Source) {
    llvm::SmallString<128> Path(Directory);
    llvm::sys::path::append(Path, Name);
    std::error_code Error;
    llvm::raw_fd_ostream Stream(Path, Error, llvm::sys::fs::OF_None);
    EXPECT_FALSE(static_cast<bool>(Error));
    Stream << Source;
    Stream.close();
    return Path.str().str();
  }

  std::string Directory;
  SourceManager SourceManagerRef;
  DiagnosticEngine Diagnostics{SourceManagerRef};
};

TEST_F(CImportTest, ImportsRecordsEnumsTypedefsGlobalsMacrosAndFunctions) {
  semir::Module Module;
  TestHooks Hooks;
  codegen::CImportOptions Options;
  Options.TargetTriple = "x86_64-unknown-linux-gnu";
  std::string Header = writeHeader("sample.h", R"c(
struct Point { int x; int y; };
typedef struct Point Point;
enum Color { Red = 1, Green = 2 };
extern int counter;
#define VALUE 42
#define NAME "pllvm"
int add(int a, int b);
)c");

  codegen::CImporter Importer(Module, Options, Hooks, Diagnostics);
  Importer.importHeader(Header, "c");

  ASSERT_TRUE(Hooks.Types.count("c.Point"));
  ASSERT_TRUE(Hooks.Types.count("c.Color"));
  semir::TypeId Point = Hooks.Types["c.Point"];
  const semir::Type &PointType = Module.Types.get(Point);
  EXPECT_EQ(PointType.Kind, semir::TypeKind::Struct);
  ASSERT_EQ(PointType.Data1, 2u);
  EXPECT_TRUE(Hooks.Globals.count("c.counter"));
  EXPECT_TRUE(Hooks.Constants.count("c.Red"));
  EXPECT_TRUE(Hooks.Constants.count("c.VALUE"));
  EXPECT_TRUE(Hooks.Constants.count("c.NAME"));
  EXPECT_TRUE(Hooks.Functions.count("add"));
  EXPECT_TRUE(Hooks.Functions.count("c.add"));
  EXPECT_FALSE(Diagnostics.hasErrors());
}

TEST_F(CImportTest, ReportsMissingHeaders) {
  semir::Module Module;
  TestHooks Hooks;
  codegen::CImportOptions Options;
  Options.TargetTriple = "x86_64-unknown-linux-gnu";
  codegen::CImporter Importer(Module, Options, Hooks, Diagnostics);
  Importer.importHeader("definitely-missing-pllvm-header.h", "c");
  EXPECT_TRUE(Diagnostics.hasErrors());
}

TEST_F(CImportTest, ClassifiesX86Aggregates) {
  semir::Module Module;
  TestHooks Hooks;
  codegen::CImportOptions Options;
  Options.TargetTriple = "x86_64-unknown-linux-gnu";
  codegen::CImporter Importer(Module, Options, Hooks, Diagnostics);

  semir::TypeId I32 = Module.Types.addInteger(32);
  semir::TypeId Record =
      Module.Types.addStruct({I32, I32, I32}, false, semir::NameId());
  EXPECT_TRUE(Importer.isCAbiAggregate(Record));

  codegen::CAbiInfo ReturnAbi;
  llvm::SmallVector<codegen::CAbiInfo, 2> ParameterAbi;
  ASSERT_TRUE(Importer.classifyCAbiSignature(Record, {Record}, ReturnAbi,
                                             ParameterAbi));
  EXPECT_TRUE(ReturnAbi.Aggregate);
  EXPECT_TRUE(ReturnAbi.Supported);
  EXPECT_EQ(ReturnAbi.ParamParts.size(), 2u);
  ASSERT_EQ(ParameterAbi.size(), 1u);
  EXPECT_TRUE(ParameterAbi[0].Aggregate);
  EXPECT_EQ(ParameterAbi[0].ParamParts.size(), 2u);
}

TEST_F(CImportTest, ClassifiesAArch64HomogeneousAggregates) {
  semir::Module Module;
  TestHooks Hooks;
  codegen::CImportOptions Options;
  Options.TargetTriple = "aarch64-unknown-linux-gnu";
  codegen::CImporter Importer(Module, Options, Hooks, Diagnostics);

  semir::TypeId F32 = Module.Types.addFloat(semir::FloatKind::Float);
  semir::TypeId Record =
      Module.Types.addStruct({F32, F32}, false, semir::NameId());
  codegen::CAbiInfo ReturnAbi;
  llvm::SmallVector<codegen::CAbiInfo, 2> ParameterAbi;
  ASSERT_TRUE(Importer.classifyCAbiSignature(Record, {Record}, ReturnAbi,
                                             ParameterAbi));
  EXPECT_TRUE(ReturnAbi.Aggregate);
  EXPECT_TRUE(ReturnAbi.AlignStack);
  ASSERT_EQ(ReturnAbi.ParamParts.size(), 1u);
  EXPECT_EQ(Module.Types.get(ReturnAbi.ParamParts[0].Type).Kind,
            semir::TypeKind::Struct);
}

} // namespace

TEST_F(CImportTest, ReportsMalformedHeaders) {
  semir::Module Module;
  TestHooks Hooks;
  codegen::CImportOptions Options;
  Options.TargetTriple = "x86_64-unknown-linux-gnu";
  std::string Header = writeHeader("malformed.h", "struct Broken { int x }\n");
  codegen::CImporter Importer(Module, Options, Hooks, Diagnostics);
  Importer.importHeader(Header, "c");
  EXPECT_TRUE(Diagnostics.hasErrors());
}

TEST_F(CImportTest, ImportsPreviouslySkippedLongDoubleAggregate) {
  semir::Module Module;
  TestHooks Hooks;
  codegen::CImportOptions Options;
  Options.TargetTriple = "x86_64-unknown-linux-gnu";
  std::string Header = writeHeader("unsupported.h", R"c(
struct Wide { long double value; };
struct Wide consume(struct Wide value);
)c");
  codegen::CImporter Importer(Module, Options, Hooks, Diagnostics);
  Importer.importHeader(Header, "c");
  EXPECT_TRUE(Hooks.Types.count("c.Wide"));
  EXPECT_TRUE(Hooks.Functions.count("consume"));
  EXPECT_TRUE(Hooks.Functions.count("c.consume"));
}
