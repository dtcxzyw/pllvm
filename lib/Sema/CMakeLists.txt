add_library(pllvmSema STATIC
  Sema.cpp)
target_include_directories(pllvmSema PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmSema PUBLIC
  pllvmCodeGen pllvmSemIR pllvmSyntax pllvmParse pllvmSupport pllvmMeta
  LLVM
  clangBasic
  ${PLLVM_LIBCLANG_TARGET})
