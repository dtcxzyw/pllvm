add_library(pllvmMeta STATIC
  Engine.cpp
  Interpreter.cpp
  JIT.cpp
  JITExecutor.cpp
  JITRuntime.cpp
  Reflection.cpp
  ValueABI.cpp)
target_include_directories(pllvmMeta PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_include_directories(pllvmMeta PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(pllvmMeta PUBLIC pllvmIR pllvmSemIR pllvmSyntax pllvmSupport LLVM)
