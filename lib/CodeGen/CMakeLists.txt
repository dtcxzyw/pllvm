add_library(pllvmCodeGen STATIC
  CodeGen.cpp
  CImport.cpp
  CImportABI.cpp
  CImportCache.cpp
  CImportDeclarations.cpp
  CImportExports.cpp
  CImportTranslationUnit.cpp
  CImportTypes.cpp
  ExportHeader.cpp)
target_include_directories(pllvmCodeGen PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_compile_definitions(pllvmCodeGen PRIVATE
  PLLVM_CLANG_PATH="${PLLVM_CLANG_EXECUTABLE}")
target_link_libraries(pllvmCodeGen PUBLIC pllvmIR pllvmSemIR pllvmSupport
  clangBasic clangCodeGen clangDriver clangFrontend
  LLVM)

# The pinned clang libraries are not ASan-instrumented.  Their public headers
# still activate BumpPtrAllocator's poisoning hooks in these translation units,
# which can poison preprocessor slabs allocated by the clang libraries before
# the instrumented glue sees them.  Keep the clang glue outside ASan.
if(PLLVM_ENABLE_ASAN)
  set_source_files_properties(
    CImport.cpp
    CImportABI.cpp
    CImportCache.cpp
    CImportDeclarations.cpp
    CImportExports.cpp
    CImportTranslationUnit.cpp
    CImportTypes.cpp
    PROPERTIES COMPILE_OPTIONS "-fno-sanitize=address")
endif()
