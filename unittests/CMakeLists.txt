# Prefer a config package (Homebrew, vcpkg, or a local install). A source build
# placed under work/gtest by setup.ps1 is found through the same hints.
find_package(GTest CONFIG QUIET
  HINTS "${PROJECT_SOURCE_DIR}/work/gtest" "${PLLVM_GTEST_ROOT}")
if(NOT GTest_FOUND)
  find_package(GTest MODULE QUIET
    HINTS "${PROJECT_SOURCE_DIR}/work/gtest" "${PLLVM_GTEST_ROOT}")
endif()
if(NOT GTest_FOUND AND NOT GTEST_FOUND)
  message(FATAL_ERROR
    "GTest not found; install googletest or run the platform setup script")
endif()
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
  Driver/LibraryTest.cpp
  Sema/SemaTest.cpp
  IR/LoweringTest.cpp
  IR/BuilderTest.cpp
  Meta/JITTest.cpp
  Meta/InterpreterTest.cpp
  Meta/ParityTest.cpp
  Meta/ReflectionTest.cpp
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
if(TARGET pllvmUbi)
  target_sources(pllvmUnitTests PRIVATE
    Ubi/TargetABITest.cpp
    Ubi/UbiTest.cpp)
  target_include_directories(pllvmUnitTests PRIVATE
    "${PROJECT_SOURCE_DIR}/lib/Ubi"
    "${PROJECT_BINARY_DIR}/lib/Ubi")
  add_dependencies(pllvmUnitTests pllvmLibcProtosInc)
  target_link_libraries(pllvmUnitTests PRIVATE pllvmUbi)
endif()
gtest_discover_tests(pllvmUnitTests)
