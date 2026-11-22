find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(pllvmUnitTests
  Support/SourceManagerTest.cpp
  Support/DiagnosticsTest.cpp
  Syntax/ParseTreeTest.cpp
  Parse/LexerTest.cpp
  Parse/ParserTest.cpp
  SemIR/SemIRTest.cpp
  Driver/OptionsTest.cpp
  Sema/SemaTest.cpp
  IR/LoweringTest.cpp)
target_link_libraries(pllvmUnitTests PRIVATE
  pllvmSupport
  pllvmSyntax
  pllvmParse
  pllvmSemIR
  pllvmDriver
  pllvmSema
  pllvmIR
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(pllvmUnitTests)
