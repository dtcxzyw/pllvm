add_library(pllvmCodeGen STATIC
  CodeGen.cpp
  CImport.cpp
  ExportHeader.cpp)
target_include_directories(pllvmCodeGen PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_compile_definitions(pllvmCodeGen PRIVATE
  PLLVM_CLANG_PATH="${PLLVM_CLANG_EXECUTABLE}")
target_link_libraries(pllvmCodeGen PUBLIC pllvmIR pllvmSemIR pllvmSupport
  clangBasic clangDriver clangFrontend
  ${PLLVM_LIBCLANG_TARGET}
  LLVM)
