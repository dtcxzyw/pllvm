add_library(pllvmMeta STATIC
  Meta.cpp
  Config.cpp
  Interpreter.cpp)
target_include_directories(pllvmMeta PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmMeta PUBLIC pllvmIR pllvmSemIR pllvmSyntax pllvmSupport LLVMCore LLVMAnalysis LLVMExecutionEngine LLVMOrcJIT LLVMJITLink LLVMPasses LLVMTransformUtils)
