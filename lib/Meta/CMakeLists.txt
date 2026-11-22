add_library(pllvmMeta STATIC
  Meta.cpp
  Config.cpp
  Interpreter.cpp
  JIT.cpp
  MetaPackage.cpp)
target_include_directories(pllvmMeta PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmMeta PUBLIC pllvmIR pllvmSemIR pllvmSyntax pllvmSupport LLVM)
