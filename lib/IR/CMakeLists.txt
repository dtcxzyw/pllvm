add_library(pllvmIR STATIC
  Lowering.cpp
  LoweringAttributes.cpp
  LoweringBlocks.cpp
  LoweringConstants.cpp
  LoweringDebugInfo.cpp
  LoweringInstructions.cpp
  LoweringMetadata.cpp
  LoweringTypes.cpp
  TestHarness.cpp
  Builder.cpp
  BuilderABI.cpp
  BuilderConstants.cpp
  BuilderDebugInfo.cpp
  BuilderFunctions.cpp
  BuilderInstructions.cpp
  BuilderMetadata.cpp
  BuilderTypes.cpp)
target_include_directories(pllvmIR PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmIR PUBLIC pllvmSemIR pllvmSupport LLVM)
