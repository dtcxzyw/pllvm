find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(pllvmUnitTests
  Support/SourceManagerTest.cpp
  Support/DiagnosticsTest.cpp
  Support/ConfigTest.cpp
  Support/VersionTest.cpp
  Syntax/ParseTreeTest.cpp
  Parse/LexerTest.cpp
  Parse/MacrosTest.cpp
  Parse/ParserTest.cpp
  Parse/ConstantParserTest.cpp
  Parse/SyntaxBuilderTest.cpp
  SemIR/SemIRTest.cpp
  Driver/OptionsTest.cpp
  Sema/SemaTest.cpp
  IR/LoweringTest.cpp
  IR/BuilderTest.cpp
  Meta/JITTest.cpp
  Meta/InterpreterTest.cpp
  Meta/ParityTest.cpp
  Meta/MetaPackageTest.cpp
  CodeGen/CodeGenTest.cpp
  CodeGen/CImportTest.cpp)
target_link_libraries(pllvmUnitTests PRIVATE
  pllvmSupport
  pllvmSyntax
  pllvmParse
  pllvmSemIR
  pllvmDriver
  pllvmSema
  pllvmIR
  pllvmMeta
  pllvmCodeGen
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(pllvmUnitTests)
