add_library(pllvmSema STATIC
  Sema.cpp
  SemaAttributes.cpp
  SemaCInterop.cpp
  SemaConstants.cpp
  SemaConstantLowering.cpp
  SemaFunctions.cpp
  SemaGlobals.cpp
  SemaImports.cpp
  SemaIntrinsics.cpp
  SemaMeta.cpp
  MetaJITEvaluator.cpp
  SemaMetadata.cpp
  SemaProcMacroAttributes.cpp
  SemaProcMacroEval.cpp
  SemaProcMacroInstructions.cpp
  SemaProcMacroTypes.cpp
  SemaProcMacros.cpp
  SemaSupport.cpp
  SemaTemplateImports.cpp
  SemaTemplates.cpp
  SemaTypes.cpp
  SemaValues.cpp)
target_include_directories(pllvmSema PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmSema PUBLIC
  pllvmCodeGen pllvmSemIR pllvmSyntax pllvmParse pllvmSupport pllvmMeta
  LLVM
  clangBasic)
