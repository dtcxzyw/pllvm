add_library(pllvmSema STATIC
  Sema.cpp)
target_include_directories(pllvmSema PUBLIC "${PROJECT_SOURCE_DIR}/include")
find_library(PLLVM_LIBCLANG_LIBRARY NAMES clang libclang
  HINTS "${LLVM_PREFIX}/lib" "${LLVM_LIBRARY_DIRS}")
if(NOT PLLVM_LIBCLANG_LIBRARY)
  message(FATAL_ERROR "libclang not found")
endif()
target_link_libraries(pllvmSema PUBLIC
  pllvmSemIR pllvmSyntax pllvmParse pllvmSupport
  LLVMCore LLVMAnalysis LLVMTransformUtils
  "${PLLVM_LIBCLANG_LIBRARY}")
