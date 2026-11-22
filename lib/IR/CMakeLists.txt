add_library(pllvmIR STATIC
  IR.cpp
  Lowering.cpp
  Builder.cpp)
target_include_directories(pllvmIR PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmIR PUBLIC pllvmSemIR pllvmSupport LLVMCore LLVMAnalysis LLVMTransformUtils)
