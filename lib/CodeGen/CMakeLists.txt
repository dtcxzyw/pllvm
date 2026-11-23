add_library(pllvmCodeGen STATIC
  CodeGen.cpp
  CImport.cpp
  ExportHeader.cpp)
target_include_directories(pllvmCodeGen PUBLIC "${PROJECT_SOURCE_DIR}/include")
find_library(PLLVM_CODEGEN_LIBCLANG_LIBRARY NAMES clang libclang
  HINTS "${LLVM_PREFIX}/lib" "${LLVM_LIBRARY_DIRS}")
if(NOT PLLVM_CODEGEN_LIBCLANG_LIBRARY)
  message(FATAL_ERROR "libclang not found")
endif()
target_link_libraries(pllvmCodeGen PUBLIC pllvmIR pllvmSemIR pllvmSupport
  clangBasic clangDriver clangFrontend
  "${PLLVM_CODEGEN_LIBCLANG_LIBRARY}"
  LLVM)
